/* SPDX-License-Identifier: GPL-2.0-or-later */
// Headless D3D11 varyings check on the sunxi GPU or WARP, after D2D's
// Gaussian blur pass wrote nothing on the A7Z (2026-12-11): its VS writes
// seven TEXCOORDs as .xy and .zw halves, its PS samples one texture at all
// fourteen coordinates. Here the VS writes N float4 TEXCOORDs the same way.
//   plain: the PS outputs sum(v_k) / (4 N), a known value per N.
//   tex:   the PS samples a solid 16x16 texture at every .xy and .zw and
//          averages: the result must be the texture colour (204, 102, 51).
//
// usage: g1-d3d-varyings.exe hw|warp [plain|tex|plainxy|texxy] [maxN]
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <string>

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

// xy modes: like D2D's downscale VS, .xy carries the coordinate and .zw is
// written as 0; the PS reads only .xy.
static bool g_xy = false;

static std::string makeVs(int n)
{
    std::string s = "struct VO { float4 pos : SV_Position;";
    for (int k = 1; k <= n; ++k) s += " float4 v" + std::to_string(k) + " : TEXCOORD" + std::to_string(k) + ";";
    s += " };\nVO main(uint id : SV_VertexID) { VO o;\n"
         "  float2 p = float2((id << 1) & 2, id & 2);\n"
         "  o.pos = float4(p * float2(2, -2) + float2(-1, 1), 0, 1);\n"
         "  float2 uv = p * 0.5;\n";
    for (int k = 1; k <= n; ++k) {
        const std::string v = "o.v" + std::to_string(k), d = std::to_string(k * 0.01);
        s += "  " + v + ".xy = uv + float2(" + d + ", 0);\n";
        s += g_xy ? "  " + v + ".zw = 0;\n" : "  " + v + ".zw = uv - float2(" + d + ", 0);\n";
    }
    return s + "  return o; }\n";
}

static std::string makePs(int n, bool tex)
{
    std::string s = "Texture2D t : register(t0); SamplerState ss : register(s0);\n"
                     "struct VO { float4 pos : SV_Position;";
    for (int k = 1; k <= n; ++k) s += " float4 v" + std::to_string(k) + " : TEXCOORD" + std::to_string(k) + ";";
    s += " };\nfloat4 main(VO i) : SV_Target { float4 c = 0;\n";
    for (int k = 1; k <= n; ++k) {
        const std::string v = "i.v" + std::to_string(k);
        if (g_xy && tex) s += "  c += t.Sample(ss, " + v + ".xy);\n";
        else if (g_xy) s += "  c.xy += " + v + ".xy;\n";
        else if (tex) s += "  c += t.Sample(ss, " + v + ".xy) + t.Sample(ss, " + v + ".zw);\n";
        else s += "  c += " + v + ";\n";
    }
    if (g_xy)
        s += tex ? "  return c / " + std::to_string(n) + ".0; }\n" : "  return float4(c.xy / " + std::to_string(n) + ".0, 0, 1); }\n";
    else
        s += tex ? "  return c / " + std::to_string(2 * n) + ".0; }\n" : "  return float4(c.xyz / " + std::to_string(2 * n) + ".0, 1); }\n";
    return s;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    const bool warp = argc > 1 && !std::strcmp(argv[1], "warp");
    const bool tex = argc > 2 && (!std::strcmp(argv[2], "tex") || !std::strcmp(argv[2], "texxy"));
    g_xy = argc > 2 && (!std::strcmp(argv[2], "texxy") || !std::strcmp(argv[2], "plainxy"));
    const int maxN = argc > 3 ? std::atoi(argv[3]) : 8;
    IDXGIAdapter *adapter = warp ? nullptr : findAdapter(L"Allwinner");
    if (!warp && !adapter) { std::printf("FAIL no Allwinner adapter\n"); return 1; }
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
    ID3D11Device *dev = nullptr;
    ID3D11DeviceContext *ctx = nullptr;
    HRESULT hr = D3D11CreateDevice(adapter, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
                                   levels, 2, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    if (FAILED(hr)) { std::printf("FAIL device 0x%08lx\n", (unsigned long)hr); return 1; }

    D3D11_TEXTURE2D_DESC td = {};
    td.Width = 16; td.Height = 16; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    unsigned texel[16 * 16];
    for (unsigned &t : texel) t = 0xff3366cc;  // (204, 102, 51, 255)
    D3D11_SUBRESOURCE_DATA init = {texel, 16 * 4, 0};
    ID3D11Texture2D *src = nullptr;
    dev->CreateTexture2D(&td, &init, &src);
    ID3D11ShaderResourceView *srv = nullptr;
    dev->CreateShaderResourceView(src, nullptr, &srv);
    D3D11_SAMPLER_DESC sd = {};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_BORDER;  // transparent black: a wrong coordinate reads 0
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    ID3D11SamplerState *smp = nullptr;
    dev->CreateSamplerState(&sd, &smp);

    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    ID3D11Texture2D *rt = nullptr, *staging = nullptr;
    dev->CreateTexture2D(&td, nullptr, &rt);
    ID3D11RenderTargetView *rtv = nullptr;
    dev->CreateRenderTargetView(rt, nullptr, &rtv);
    td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    dev->CreateTexture2D(&td, nullptr, &staging);

    for (int n = 1; n <= maxN; ++n) {
        const std::string vsrc = makeVs(n), psrc = makePs(n, tex);
        ID3DBlob *vsb = nullptr, *psb = nullptr, *err = nullptr;
        if (FAILED(D3DCompile(vsrc.c_str(), vsrc.size(), "vs", nullptr, nullptr, "main", "vs_4_0", 0, 0, &vsb, &err)) ||
            FAILED(D3DCompile(psrc.c_str(), psrc.size(), "ps", nullptr, nullptr, "main", "ps_4_0", 0, 0, &psb, &err))) {
            std::printf("FAIL compile n=%d %s\n", n, err ? (const char *)err->GetBufferPointer() : "");
            return 1;
        }
        ID3D11VertexShader *vs = nullptr;
        ID3D11PixelShader *ps = nullptr;
        dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs);
        dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps);
        const float clear[4] = {0, 0, 0, 0};
        ctx->ClearRenderTargetView(rtv, clear);
        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        D3D11_VIEWPORT vp = {0, 0, 16, 16, 0, 1};
        ctx->RSSetViewports(1, &vp);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(vs, nullptr, 0);
        ctx->PSSetShader(ps, nullptr, 0);
        ctx->PSSetShaderResources(0, 1, &srv);
        ctx->PSSetSamplers(0, 1, &smp);
        ctx->Draw(3, 0);
        ctx->CopyResource(staging, rt);
        D3D11_MAPPED_SUBRESOURCE m;
        if (FAILED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m))) { std::printf("FAIL map\n"); return 1; }
        const unsigned char *p = (const unsigned char *)m.pData + 8 * m.RowPitch + 8 * 4;
        std::printf("%s %s n=%d: (%u, %u, %u, %u)\n", warp ? "warp" : "hw", argc > 2 ? argv[2] : "plain", n, p[0], p[1], p[2], p[3]);
        ctx->Unmap(staging, 0);
        vs->Release(); ps->Release(); vsb->Release(); psb->Release();
    }
    return 0;
}
