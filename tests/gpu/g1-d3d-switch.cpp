/* SPDX-License-Identifier: GPL-2.0-or-later */
// Headless D3D11 check of the switch statement (DXBC switch / case / default /
// break / endswitch) on the sunxi GPU or WARP. sunxi_gpu 1.0.0.738 failed the
// creation of every shader with one that its TGSI path took (E_OUTOFMEMORY).
//
// A 16x16 target is drawn with a full screen triangle; the pixel shader
// switches on x % 8 with cases that share a body, a default in the middle, a
// loop, a texture read and a switch inside a case. The vertex shader switches
// on SV_VertexID. Every pixel is compared with the value computed here.
//
// usage: g1-d3d-switch.exe hw|warp
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>

static const char kVs[] =
    "struct VO { float4 pos : SV_Position; float2 k : TEXCOORD0; };\n"
    "VO main(uint id : SV_VertexID) { VO o; float2 p;\n"
    "  [call] switch (id) { case 0: p = float2(-1, 1); break; case 1: p = float2(3, 1); break;\n"
    "    default: p = float2(-1, -3); break; }\n"
    "  o.pos = float4(p, 0, 1); o.k = float2(0.25, 0.5); return o; }\n";

static const char kPs[] =
    "Texture2D t0 : register(t0); Texture2D t3 : register(t3); SamplerState s1 : register(s1);\n"
    "cbuffer C : register(b0) { uint4 sel; };\n"
    "struct VO { float4 pos : SV_Position; float2 k : TEXCOORD0; };\n"
    "float4 main(VO i) : SV_Target { uint x = (uint)i.pos.x, y = (uint)i.pos.y; float v = 0; float g = 0;\n"
    "  [forcecase] switch (x % 8) {\n"
    "    case 0: v = 10; break;\n"
    "    case 1: case 2: v = 20 + x % 8; break;\n"
    "    default: v = 99; break;\n"
    "    case 3: { for (uint n = 0; n < y; ++n) { if (n == 9) break; v += 3; } } break;\n"
    "    case 4: v = t0.Sample(s1, i.k).x * 255; g = 1; break;\n"
    "    case 5: v = t3.SampleLevel(s1, i.k, 0).y * 255; g = 2; break;\n"
    "    case 6: { [forcecase] switch (y % 4 + sel.x) { case 0: v = 60; break; case 1: v = 61; break; case 7: v = 67; break; default: v = 69; break; } } break;\n"
    "  }\n"
    "  return float4(v / 255, g / 255, y / 255.0, 1); }\n";

static IDXGIAdapter *findAdapter()
{
    IDXGIFactory1 *factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void **)&factory))) return nullptr;
    IDXGIAdapter1 *adapter = nullptr, *found = nullptr;
    for (UINT i = 0; factory->EnumAdapters1(i, &adapter) == S_OK; ++i) {
        DXGI_ADAPTER_DESC1 desc;
        adapter->GetDesc1(&desc);
        if (!found && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && desc.VendorId != 0x1414) found = adapter;
        else adapter->Release();
    }
    factory->Release();
    return found;
}

static void expected(unsigned x, unsigned y, unsigned char *e)
{
    unsigned v = 99, g = 0;
    switch (x % 8) {
    case 0: v = 10; break;
    case 1: case 2: v = 20 + x % 8; break;
    case 3: v = 3 * (y < 9 ? y : 9); break;
    case 4: v = 204; g = 1; break;
    case 5: v = 102; g = 2; break;
    case 6: v = y % 4 == 0 ? 60 : y % 4 == 1 ? 61 : 69; break;
    }
    e[0] = (unsigned char)v; e[1] = (unsigned char)g; e[2] = (unsigned char)y; e[3] = 255;
}

static int run(bool warp, D3D_FEATURE_LEVEL level, const char *vsm, const char *psm)
{
    IDXGIAdapter *adapter = warp ? nullptr : findAdapter();
    if (!warp && !adapter) { std::printf("FAIL no hardware adapter\n"); return 1; }
    ID3D11Device *dev = nullptr;
    ID3D11DeviceContext *ctx = nullptr;
    HRESULT hr = D3D11CreateDevice(adapter, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
                                   &level, 1, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    if (FAILED(hr)) { std::printf("FAIL device 0x%08lx\n", (unsigned long)hr); return 1; }
    ID3DBlob *vsb = nullptr, *psb = nullptr, *err = nullptr;
    if (FAILED(D3DCompile(kVs, sizeof kVs - 1, "vs", nullptr, nullptr, "main", vsm, 0, 0, &vsb, &err)) ||
        FAILED(D3DCompile(kPs, sizeof kPs - 1, "ps", nullptr, nullptr, "main", psm, 0, 0, &psb, &err))) {
        std::printf("FAIL compile %s\n", err ? (const char *)err->GetBufferPointer() : "");
        return 1;
    }
    ID3DBlob *text = nullptr;
    int switches = 0;
    if (SUCCEEDED(D3DDisassemble(psb->GetBufferPointer(), psb->GetBufferSize(), 0, nullptr, &text)))
        for (const char *p = (const char *)text->GetBufferPointer(); (p = std::strstr(p, "switch ")) != nullptr; ++p) ++switches;
    ID3D11VertexShader *vs = nullptr;
    ID3D11PixelShader *ps = nullptr;
    const HRESULT hv = dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs);
    const HRESULT hp = dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps);
    if (FAILED(hv) || FAILED(hp) || !switches) {
        std::printf("%s %s: FAIL vs 0x%08lx ps 0x%08lx, %d switch instructions\n", warp ? "warp" : "hw", psm,
                    (unsigned long)hv, (unsigned long)hp, switches);
        return 1;
    }

    D3D11_TEXTURE2D_DESC td = {};
    td.Width = td.Height = 16; td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    static unsigned a[256], b[256];
    for (unsigned &t : a) t = 0xff0000cc;       // x = 204
    for (unsigned &t : b) t = 0xff006600;       // y = 102
    D3D11_SUBRESOURCE_DATA ia = {a, 64, 0}, ib = {b, 64, 0};
    ID3D11Texture2D *ta = nullptr, *tb = nullptr, *rt = nullptr, *st = nullptr;
    ID3D11ShaderResourceView *va = nullptr, *vb = nullptr;
    ID3D11RenderTargetView *rtv = nullptr;
    ID3D11SamplerState *smp = nullptr;
    ID3D11Buffer *cb = nullptr;
    dev->CreateTexture2D(&td, &ia, &ta);
    dev->CreateTexture2D(&td, &ib, &tb);
    dev->CreateShaderResourceView(ta, nullptr, &va);
    dev->CreateShaderResourceView(tb, nullptr, &vb);
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    dev->CreateTexture2D(&td, nullptr, &rt);
    dev->CreateRenderTargetView(rt, nullptr, &rtv);
    td.BindFlags = 0; td.Usage = D3D11_USAGE_STAGING; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    dev->CreateTexture2D(&td, nullptr, &st);
    D3D11_SAMPLER_DESC sd = {};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    dev->CreateSamplerState(&sd, &smp);
    const UINT zero[4] = {};
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = 16; bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_SUBRESOURCE_DATA ic = {zero, 0, 0};
    dev->CreateBuffer(&bd, &ic, &cb);

    const float clear[4] = {1, 0, 1, 0};
    ctx->ClearRenderTargetView(rtv, clear);
    ctx->OMSetRenderTargets(1, &rtv, nullptr);
    D3D11_VIEWPORT vp = {0, 0, 16, 16, 0, 1};
    ctx->RSSetViewports(1, &vp);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(vs, nullptr, 0);
    ctx->PSSetShader(ps, nullptr, 0);
    ctx->PSSetConstantBuffers(0, 1, &cb);
    ctx->PSSetShaderResources(0, 1, &va);
    ctx->PSSetShaderResources(3, 1, &vb);
    ctx->PSSetSamplers(1, 1, &smp);
    ctx->Draw(3, 0);
    ctx->CopyResource(st, rt);
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ctx->Map(st, 0, D3D11_MAP_READ, 0, &m))) { std::printf("FAIL map\n"); return 1; }
    int bad = 0;
    for (unsigned y = 0; y < 16; ++y)
        for (unsigned x = 0; x < 16; ++x) {
            const unsigned char *p = (const unsigned char *)m.pData + y * m.RowPitch + x * 4;
            unsigned char e[4];
            expected(x, y, e);
            if (std::memcmp(p, e, 4) && bad++ < 8)
                std::printf("  (%u,%u): %u %u %u %u, expected %u %u %u %u\n", x, y, p[0], p[1], p[2], p[3], e[0], e[1], e[2], e[3]);
        }
    ctx->Unmap(st, 0);
    std::printf("%s %s: %d switch instructions, %d wrong pixels\n", warp ? "warp" : "hw", psm, switches, bad);
    ctx->Release();
    dev->Release();
    return bad ? 1 : 0;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    const bool warp = argc > 1 && !std::strcmp(argv[1], "warp");
    int bad = run(warp, D3D_FEATURE_LEVEL_10_0, "vs_4_0", "ps_4_0");
    bad += run(warp, D3D_FEATURE_LEVEL_11_0, "vs_4_0", "ps_4_0");
    bad += run(warp, D3D_FEATURE_LEVEL_11_0, "vs_5_0", "ps_5_0");
    std::printf("%s: %d of 3 failed\n", bad ? "FAIL" : "PASS", bad);
    return bad;
}
