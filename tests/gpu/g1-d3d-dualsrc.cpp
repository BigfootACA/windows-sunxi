/* SPDX-License-Identifier: GPL-2.0-or-later */
// Headless D3D11 dual-source blending check (ClearType's blend) on the sunxi
// GPU or WARP. The target is cleared to 0.5 grey, a full-screen triangle
// outputs o0 = (1,0,0,1) and o1 = (0.25,0.5,0.75,1) with
// SrcBlend = ONE, DestBlend = INV_SRC1_COLOR, so the result must be
// o0 + 0.5 * (1 - o1) = (1.0, 0.25, 0.125). Without dual-source support the
// UMD turned INV_SRC1_COLOR into ONE (result 1.0, 0.5, 0.5).
//
// usage: g1-d3d-dualsrc.exe hw|warp
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <cstdio>
#include <cstring>
#include <cwchar>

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
    "  float2 p = float2((id << 1) & 2, id & 2);\n"
    "  return float4(p * float2(2, -2) + float2(-1, 1), 0, 1);\n"
    "}\n";
static const char *kPs =
    "struct PO { float4 c0 : SV_Target0; float4 c1 : SV_Target1; };\n"
    "PO main() { PO o; o.c0 = float4(1, 0, 0, 1); o.c1 = float4(0.25, 0.5, 0.75, 1); return o; }\n";

int main(int argc, char **argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    const bool warp = argc > 1 && !std::strcmp(argv[1], "warp");
    IDXGIAdapter *adapter = warp ? nullptr : findAdapter(L"PowerVR");
    if (!warp && !adapter) { std::printf("FAIL no PowerVR adapter\n"); return 1; }
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
    ID3D11Device *dev = nullptr;
    ID3D11DeviceContext *ctx = nullptr;
    HRESULT hr = D3D11CreateDevice(adapter, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
                                   levels, 2, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    if (FAILED(hr)) { std::printf("FAIL device 0x%08lx\n", (unsigned long)hr); return 1; }

    ID3DBlob *vsb = nullptr, *psb = nullptr, *err = nullptr;
    if (FAILED(D3DCompile(kVs, std::strlen(kVs), "vs", nullptr, nullptr, "main", "vs_4_0", 0, 0, &vsb, &err)) ||
        FAILED(D3DCompile(kPs, std::strlen(kPs), "ps", nullptr, nullptr, "main", "ps_4_0", 0, 0, &psb, &err))) {
        std::printf("FAIL compile %s\n", err ? (const char *)err->GetBufferPointer() : "");
        return 1;
    }
    ID3D11VertexShader *vs = nullptr;
    ID3D11PixelShader *ps = nullptr;
    dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs);
    dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps);

    D3D11_BLEND_DESC bd = {};
    bd.RenderTarget[0].BlendEnable = TRUE;
    bd.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
    bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC1_COLOR;
    bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
    bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    ID3D11BlendState *blend = nullptr;
    hr = dev->CreateBlendState(&bd, &blend);
    if (FAILED(hr)) { std::printf("FAIL blend state 0x%08lx\n", (unsigned long)hr); return 1; }

    D3D11_TEXTURE2D_DESC td = {};
    td.Width = 16; td.Height = 16; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_RENDER_TARGET;
    ID3D11Texture2D *rt = nullptr, *staging = nullptr;
    dev->CreateTexture2D(&td, nullptr, &rt);
    ID3D11RenderTargetView *rtv = nullptr;
    dev->CreateRenderTargetView(rt, nullptr, &rtv);
    td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    dev->CreateTexture2D(&td, nullptr, &staging);

    const float grey[4] = {0.5f, 0.5f, 0.5f, 1.0f};
    ctx->ClearRenderTargetView(rtv, grey);
    ctx->OMSetRenderTargets(1, &rtv, nullptr);
    const float bf[4] = {0, 0, 0, 0};
    ctx->OMSetBlendState(blend, bf, 0xffffffff);
    D3D11_VIEWPORT vp = {0, 0, 16, 16, 0, 1};
    ctx->RSSetViewports(1, &vp);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(vs, nullptr, 0);
    ctx->PSSetShader(ps, nullptr, 0);
    ctx->Draw(3, 0);
    ctx->CopyResource(staging, rt);
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m))) { std::printf("FAIL map\n"); return 1; }
    const unsigned char *p = (const unsigned char *)m.pData + 8 * m.RowPitch + 8 * 4;
    std::printf("%s: pixel = (%u, %u, %u, %u), want ~(255, 64, 32, 255)\n", warp ? "warp" : "hw", p[0], p[1], p[2], p[3]);
    ctx->Unmap(staging, 0);
    return 0;
}
