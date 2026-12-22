/* SPDX-License-Identifier: GPL-2.0-or-later */
// Headless D3D11 4x MSAA check on the sunxi GPU or WARP: draw a white
// triangle with a slanted edge into a 4x multisampled B8G8R8A8 target,
// ResolveSubresource it, read back and count edge pixels with partial
// coverage (an MSAA edge has values other than 0 and 255).
//
// usage: g1-d3d-msaa.exe hw|warp
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <vector>

static IDXGIAdapter *findAdapter(const wchar_t *needle)
{
    IDXGIFactory1 *factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void **)&factory))) return nullptr;
    IDXGIAdapter1 *adapter = nullptr, *found = nullptr;
    for (UINT i = 0; factory->EnumAdapters1(i, &adapter) == S_OK; ++i) {
        DXGI_ADAPTER_DESC1 desc;
        adapter->GetDesc1(&desc);
        if (!found && wcsstr(desc.Description, needle)) found = adapter;
        else adapter->Release();
    }
    factory->Release();
    return found;
}

static const char *kVs =
    "float4 main(uint id : SV_VertexID) : SV_Position {\n"
    "  float2 p[3] = { float2(-0.9, -0.9), float2(-0.8, 0.9), float2(0.9, -0.7) };  /* clockwise: front-facing */\n"
    "  return float4(p[id], 0, 1);\n"
    "}\n";
// Same triangle without a dynamically indexed local array (indexable temp).
static const char *kVsArith =
    "float4 main(uint id : SV_VertexID) : SV_Position {\n"
    "  float x = id == 0 ? -0.9 : (id == 1 ? -0.8 : 0.9);\n"
    "  float y = id == 0 ? -0.9 : (id == 1 ? 0.9 : -0.7);\n"
    "  return float4(x, y, 0, 1);\n"
    "}\n";
// Same triangle from a static const array: fxc emits an immediate constant
// buffer read icb[r0.x] (kVs above becomes dcl_indexableTemp x0[3]).
static const char *kVsIcb =
    "static const float2 p[3] = { float2(-0.9, -0.9), float2(-0.8, 0.9), float2(0.9, -0.7) };\n"
    "float4 main(uint id : SV_VertexID) : SV_Position {\n"
    "  return float4(p[id], 0, 1);\n"
    "}\n";
static const char *kPs = "float4 main() : SV_Target { return float4(1, 1, 1, 1); }\n";

int main(int argc, char **argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    const bool warp = argc > 1 && !std::strcmp(argv[1], "warp");
    // mode: draw (default) = draw into 4x + resolve; clear = clear 4x to white + resolve;
    // 1x = draw into a single-sampled target (no resolve)
    const char *mode = argc > 2 ? argv[2] : "draw";
    const bool clearOnly = !std::strcmp(mode, "clear");
    // "1xa" / "drawa": the same with the arithmetic vertex shader
    // "1xc" / "drawc": the same with the immediate constant buffer shader
    const bool arith = !std::strcmp(mode, "1xa") || !std::strcmp(mode, "drawa");
    const bool icb = !std::strcmp(mode, "1xc") || !std::strcmp(mode, "drawc");
    const bool single = !std::strcmp(mode, "1x") || !std::strcmp(mode, "1xa") || !std::strcmp(mode, "1xc");
    const char *vsSrc = arith ? kVsArith : icb ? kVsIcb : kVs;
    IDXGIAdapter *adapter = warp ? nullptr : findAdapter(L"Allwinner");
    if (!warp && !adapter) { std::printf("FAIL no Allwinner adapter\n"); return 1; }
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
    ID3D11Device *dev = nullptr;
    ID3D11DeviceContext *ctx = nullptr;
    HRESULT hr = D3D11CreateDevice(adapter, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
                                   levels, 2, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    if (FAILED(hr)) { std::printf("FAIL device 0x%08lx\n", (unsigned long)hr); return 1; }
    UINT q = 0;
    dev->CheckMultisampleQualityLevels(DXGI_FORMAT_B8G8R8A8_UNORM, 4, &q);
    std::printf("%s: 4x quality levels for B8G8R8A8 = %u\n", warp ? "warp" : "hw", q);
    if (!q && !single) return 2;

    ID3DBlob *vsb = nullptr, *psb = nullptr, *err = nullptr;
    if (FAILED(D3DCompile(vsSrc, std::strlen(vsSrc), "vs", nullptr, nullptr, "main", "vs_4_0", 0, 0, &vsb, &err)) ||
        FAILED(D3DCompile(kPs, std::strlen(kPs), "ps", nullptr, nullptr, "main", "ps_4_0", 0, 0, &psb, &err))) {
        std::printf("FAIL compile %s\n", err ? (const char *)err->GetBufferPointer() : "");
        return 1;
    }
    ID3D11VertexShader *vs = nullptr;
    ID3D11PixelShader *ps = nullptr;
    dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs);
    dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps);

    const UINT S = 128;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = S; td.Height = S; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = single ? 1 : 4; td.SampleDesc.Quality = 0;
    td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_RENDER_TARGET;
    ID3D11Texture2D *ms = nullptr;
    hr = dev->CreateTexture2D(&td, nullptr, &ms);
    if (FAILED(hr)) { std::printf("FAIL create 4x RT 0x%08lx\n", (unsigned long)hr); return 1; }
    ID3D11RenderTargetView *rtv = nullptr;
    hr = dev->CreateRenderTargetView(ms, nullptr, &rtv);
    if (FAILED(hr)) { std::printf("FAIL 4x RTV 0x%08lx\n", (unsigned long)hr); return 1; }
    td.SampleDesc.Count = 1; td.BindFlags = 0;
    ID3D11Texture2D *resolved = nullptr;
    dev->CreateTexture2D(&td, nullptr, &resolved);
    td.Usage = D3D11_USAGE_STAGING; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D *staging = nullptr;
    dev->CreateTexture2D(&td, nullptr, &staging);

    const float black[4] = {0, 0, 0, 1}, whiteColor[4] = {1, 1, 1, 1};
    ctx->ClearRenderTargetView(rtv, clearOnly ? whiteColor : black);
    if (!clearOnly) {
        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        D3D11_VIEWPORT vp = {0, 0, (float)S, (float)S, 0, 1};
        ctx->RSSetViewports(1, &vp);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(vs, nullptr, 0);
        ctx->PSSetShader(ps, nullptr, 0);
        ctx->Draw(3, 0);
    }
    if (single)
        ctx->CopyResource(staging, ms);
    else {
        ctx->ResolveSubresource(resolved, 0, ms, 0, DXGI_FORMAT_B8G8R8A8_UNORM);
        ctx->CopyResource(staging, resolved);
    }
    D3D11_MAPPED_SUBRESOURCE m;
    hr = ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m);
    if (FAILED(hr) || !m.pData) { std::printf("FAIL Map 0x%08lx\n", (unsigned long)hr); return 1; }
    unsigned white = 0, partial = 0, black0 = 0;
    for (UINT y = 0; y < S; ++y)
        for (UINT x = 0; x < S; ++x) {
            const unsigned char v = ((const unsigned char *)m.pData)[y * m.RowPitch + x * 4];
            if (v == 255) ++white; else if (v == 0) ++black0; else ++partial;
        }
    ctx->Unmap(staging, 0);
    std::printf("%s: white=%u black=%u partial(edge AA)=%u\n", warp ? "warp" : "hw", white, black0, partial);
    return 0;
}
