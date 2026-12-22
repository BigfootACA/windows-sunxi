/* SPDX-License-Identifier: GPL-2.0-or-later */
// Headless D3D11 check of per-instance R16G16_SINT (and other 16-bit)
// vertex attributes on the sunxi GPU or WARP. Each instance draws one point
// into its own pixel of an N x 1 R32G32_SINT target and writes the attribute
// value it fetched; negative values must come back sign-extended.
// D2D's text instances use R16G16_SINT elements; glyphs with negative
// coordinates were missing from Task Manager's glyph atlas.
//
// usage: g1-d3d-sint16.exe hw|warp [offset]   (offset: VB byte offset)
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <cstdio>
#include <cstdlib>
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

static const UINT N = 8;
static const char *kVs =
    "struct VO { float4 pos : SV_Position; nointerpolation int2 v : V; };\n"
    "VO main(int2 v : V, uint inst : SV_InstanceID) {\n"
    "  VO o;\n"
    "  o.pos = float4(((float)inst + 0.5) / 8.0 * 2.0 - 1.0, 0, 0, 1);\n"
    "  o.v = v;\n"
    "  return o;\n"
    "}\n";
static const char *kPs = "int2 main(float4 pos : SV_Position, nointerpolation int2 v : V) : SV_Target { return v; }\n";

int main(int argc, char **argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    const bool warp = argc > 1 && !std::strcmp(argv[1], "warp");
    const UINT vbOffset = argc > 2 ? (UINT)std::strtoul(argv[2], nullptr, 0) : 0;
    IDXGIAdapter *adapter = warp ? nullptr : findAdapter(L"Allwinner");
    if (!warp && !adapter) { std::printf("FAIL no Allwinner adapter\n"); return 1; }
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

    // per-instance R16G16_SINT, D2D-like 16-byte stride
    const D3D11_INPUT_ELEMENT_DESC el[] = {
        {"V", 0, DXGI_FORMAT_R16G16_SINT, 0, 0, D3D11_INPUT_PER_INSTANCE_DATA, 1},
    };
    ID3D11InputLayout *il = nullptr;
    hr = dev->CreateInputLayout(el, 1, vsb->GetBufferPointer(), vsb->GetBufferSize(), &il);
    if (FAILED(hr)) { std::printf("FAIL input layout 0x%08lx\n", (unsigned long)hr); return 1; }

    const short vals[N][2] = {{5, 7},     {-5, -7},  {-300, 300}, {1234, -1},
                              {-32768, 32767}, {-1, 0}, {100, -200}, {0, -32768}};
    const UINT stride = 16;
    unsigned char data[4096] = {};
    for (UINT i = 0; i < N; ++i)
        std::memcpy(data + vbOffset + i * stride, vals[i], 4);
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = sizeof(data);
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    D3D11_SUBRESOURCE_DATA init = {data, 0, 0};
    ID3D11Buffer *vb = nullptr;
    dev->CreateBuffer(&bd, &init, &vb);

    D3D11_TEXTURE2D_DESC td = {};
    td.Width = N; td.Height = 1; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R32G32_SINT; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_RENDER_TARGET;
    ID3D11Texture2D *rt = nullptr;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &rt))) { std::printf("FAIL rt\n"); return 1; }
    ID3D11RenderTargetView *rtv = nullptr;
    dev->CreateRenderTargetView(rt, nullptr, &rtv);
    td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D *staging = nullptr;
    dev->CreateTexture2D(&td, nullptr, &staging);

    const UINT clear[4] = {0x7eadbeef, 0x7eadbeef, 0, 0};
    ctx->ClearRenderTargetView(rtv, reinterpret_cast<const float *>(clear));
    ctx->OMSetRenderTargets(1, &rtv, nullptr);
    D3D11_VIEWPORT vp = {0, 0, (float)N, 1, 0, 1};
    ctx->RSSetViewports(1, &vp);
    ctx->IASetInputLayout(il);
    ctx->IASetVertexBuffers(0, 1, &vb, &stride, &vbOffset);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_POINTLIST);
    ctx->VSSetShader(vs, nullptr, 0);
    ctx->PSSetShader(ps, nullptr, 0);
    ctx->DrawInstanced(1, N, 0, 0);
    ctx->CopyResource(staging, rt);
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m))) { std::printf("FAIL map\n"); return 1; }
    const int *px = (const int *)m.pData;
    unsigned bad = 0;
    for (UINT i = 0; i < N; ++i) {
        const bool ok = px[i * 2] == vals[i][0] && px[i * 2 + 1] == vals[i][1];
        if (!ok) ++bad;
        std::printf("  inst %u: want (%d,%d) got (%d,%d)%s\n", i, vals[i][0], vals[i][1], px[i * 2],
                    px[i * 2 + 1], ok ? "" : "  <-- WRONG");
    }
    ctx->Unmap(staging, 0);
    std::printf("%s offset=%u: %u/%u instances wrong\n", warp ? "warp" : "hw", vbOffset, bad, N);
    return 0;
}
