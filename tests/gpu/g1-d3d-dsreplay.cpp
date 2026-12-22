/* SPDX-License-Identifier: GPL-2.0-or-later */
// Replays the first pass of Direct2D's blur/shadow effects (a 4-tap
// rotated-grid resample of the source bitmap into the effect's intermediate)
// with a line-by-line HLSL copy of D2D's shaders (TGSI from SUNXI_DRAWLOG
// dump mode) and the draw's own vertices and VS constants (SUNXI_DUMPDIR:
// d2_vb0.bin at offset 576, d2_cb0.bin). On the A7Z (2026-12-11) this pass
// left the opaque interior at alpha 191 (= 3/4 of 255) where WARP has 255.
// The source here is an opaque solid 512x256 texture, so the output must be
// opaque wherever the quad lands.
//
// usage: g1-d3d-dsreplay.exe hw|warp dumpdir [variant]
//   variant 0: D2D's shaders; 1..4: the PS returns only tap 1..4;
//           5: (o1.xy, o2.xy) as RGBA; 6: (o3.xy, o4.xy) as RGBA.
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <string>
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

static std::vector<BYTE> readFile(const char *dir, const char *name)
{
    char path[MAX_PATH];
    std::snprintf(path, sizeof(path), "%s\\%s", dir, name);
    std::vector<BYTE> data;
    FILE *f = std::fopen(path, "rb");
    if (!f) return data;
    std::fseek(f, 0, SEEK_END);
    data.resize((size_t)std::ftell(f));
    std::fseek(f, 0, SEEK_SET);
    if (std::fread(data.data(), 1, data.size(), f) != data.size()) data.clear();
    std::fclose(f);
    return data;
}

// D2D's VS, TGSI line by line: IMM[1] = {-0.125, -0.375, 0.125, 0.375}.
static const char *kVs =
    "cbuffer C : register(b0) { float4 c[3]; }\n"
    "struct VI { float4 p : P0; float4 a : P1; float4 b : P2; };\n"
    "struct VO { float4 pos : SV_Position; float4 o1 : TEXCOORD1; float4 o2 : TEXCOORD2; float4 o3 : TEXCOORD3; float4 o4 : TEXCOORD4; };\n"
    "VO main(VI i) { VO o; float4 t0, t1, t2, t3;\n"
    "  const float4 imm = float4(-0.125, -0.375, 0.125, 0.375);\n"
    "  o.pos = i.p;\n"
    "  o.o1.zw = 0;\n"
    "  t0 = i.a.yyyy + imm;\n"
    "  t1 = t0 * c[1].xxxx;\n"
    "  t2 = i.a.xxxx + imm.wxyz;\n"
    "  t1 = c[0].xxxx * t2 + t1;\n"
    "  t1 = t1 + c[2].xxxx;\n"
    "  t3 = t0 * c[1].zzzz;\n"
    "  t0 = t0 * c[1].yyyy;\n"
    "  t0 = c[0].yyyy * t2 + t0;\n"
    "  t2 = c[0].zzzz * t2 + t3;\n"
    "  t2 = t2 + c[2].zzzz;\n"
    "  t0 = t0 + c[2].yyyy;\n"
    "  t0 = t0 / t2;\n"
    "  t1 = t1 / t2;\n"
    "  t1 = -t1 + i.a.xxxx;\n"
    "  t1 = -t1 * i.b.zzzz + i.b.xxxx;\n"
    "  t0 = -t0 + i.a.yyyy;\n"
    "  t0 = -t0 * i.b.wwww + i.b.yyyy;\n"
    "  o.o1.x = t1.x; o.o1.y = t0.x;\n"
    "  o.o2.x = t1.y; o.o2.y = t0.y; o.o2.zw = 0;\n"
    "  o.o3.x = t1.z; o.o4.x = t1.w; o.o3.y = t0.z; o.o4.y = t0.w;\n"
    "  o.o3.zw = 0; o.o4.zw = 0;\n"
    "  return o; }\n";

static std::string makePs(int variant)
{
    std::string s = "Texture2D t : register(t0); SamplerState s : register(s0);\n"
                    "struct VO { float4 pos : SV_Position; float4 o1 : TEXCOORD1; float4 o2 : TEXCOORD2; float4 o3 : TEXCOORD3; float4 o4 : TEXCOORD4; };\n"
                    "float4 main(VO i) : SV_Target {\n";
    if (variant == 0)
        s += "  float4 r = t.Sample(s, i.o1.xy) + t.Sample(s, i.o2.xy);\n"
             "  r += t.Sample(s, i.o3.xy); r += t.Sample(s, i.o4.xy);\n"
             "  return r * 0.25; }\n";
    else if (variant == 5)
        s += "  return float4(i.o1.xy, i.o2.xy); }\n";
    else if (variant == 6)
        s += "  return float4(i.o3.xy, i.o4.xy); }\n";
    else
        s += "  return t.Sample(s, i.o" + std::to_string(variant) + ".xy); }\n";
    return s;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 3) { std::printf("usage: %s hw|warp dumpdir [variant]\n", argv[0]); return 2; }
    const bool warp = !std::strcmp(argv[1], "warp");
    const int variant = argc > 3 ? std::atoi(argv[3]) : 0;
    if (variant < 0 || variant > 6) return 2;
    std::vector<BYTE> vb = readFile(argv[2], "d2_vb0.bin"), cb = readFile(argv[2], "d2_cb0.bin");
    if (vb.size() < 576 + 6 * 48 || cb.size() < 48) { std::printf("FAIL dump files\n"); return 1; }

    IDXGIAdapter *adapter = warp ? nullptr : findAdapter(L"Allwinner");
    if (!warp && !adapter) { std::printf("FAIL no Allwinner adapter\n"); return 1; }
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
    ID3D11Device *dev = nullptr;
    ID3D11DeviceContext *ctx = nullptr;
    HRESULT hr = D3D11CreateDevice(adapter, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
                                   levels, 2, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    if (FAILED(hr)) { std::printf("FAIL device 0x%08lx\n", (unsigned long)hr); return 1; }

    const std::string psrc = makePs(variant);
    ID3DBlob *vsb = nullptr, *psb = nullptr, *err = nullptr;
    if (FAILED(D3DCompile(kVs, std::strlen(kVs), "vs", nullptr, nullptr, "main", "vs_4_0", 0, 0, &vsb, &err)) ||
        FAILED(D3DCompile(psrc.c_str(), psrc.size(), "ps", nullptr, nullptr, "main", "ps_4_0", 0, 0, &psb, &err))) {
        std::printf("FAIL compile %s\n", err ? (const char *)err->GetBufferPointer() : "");
        return 1;
    }
    ID3D11VertexShader *vs = nullptr;
    ID3D11PixelShader *ps = nullptr;
    dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs);
    dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps);
    const D3D11_INPUT_ELEMENT_DESC el[] = {
        {"P", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"P", 1, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"P", 2, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 32, D3D11_INPUT_PER_VERTEX_DATA, 0},
    };
    ID3D11InputLayout *layout = nullptr;
    hr = dev->CreateInputLayout(el, 3, vsb->GetBufferPointer(), vsb->GetBufferSize(), &layout);
    if (FAILED(hr)) { std::printf("FAIL layout 0x%08lx\n", (unsigned long)hr); return 1; }

    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = 6 * 48; bd.Usage = D3D11_USAGE_DEFAULT; bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    D3D11_SUBRESOURCE_DATA vinit = {vb.data() + 576, 0, 0};
    ID3D11Buffer *vbuf = nullptr, *cbuf = nullptr;
    dev->CreateBuffer(&bd, &vinit, &vbuf);
    bd.ByteWidth = 48; bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_SUBRESOURCE_DATA cinit = {cb.data(), 0, 0};
    dev->CreateBuffer(&bd, &cinit, &cbuf);

    // Source: opaque solid 512x256 (the effect input bitmap's size).
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = 512; td.Height = 256; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    std::vector<unsigned> texels(512 * 256, 0xff3264c8u);
    D3D11_SUBRESOURCE_DATA tinit = {texels.data(), 512 * 4, 0};
    ID3D11Texture2D *src = nullptr;
    dev->CreateTexture2D(&td, &tinit, &src);
    ID3D11ShaderResourceView *srv = nullptr;
    dev->CreateShaderResourceView(src, nullptr, &srv);
    D3D11_SAMPLER_DESC sd = {};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_BORDER;  // transparent black
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    ID3D11SamplerState *smp = nullptr;
    dev->CreateSamplerState(&sd, &smp);

    td.Width = 512; td.Height = 512; td.BindFlags = D3D11_BIND_RENDER_TARGET;
    ID3D11Texture2D *rt = nullptr, *staging = nullptr;
    dev->CreateTexture2D(&td, nullptr, &rt);
    ID3D11RenderTargetView *rtv = nullptr;
    dev->CreateRenderTargetView(rt, nullptr, &rtv);
    td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    dev->CreateTexture2D(&td, nullptr, &staging);

    const float clear[4] = {0, 0, 0, 0};
    ctx->ClearRenderTargetView(rtv, clear);
    ctx->OMSetRenderTargets(1, &rtv, nullptr);
    D3D11_VIEWPORT vp = {0, 0, 512, 512, 0, 1};
    ctx->RSSetViewports(1, &vp);
    const UINT stride = 48, offset = 0;
    ctx->IASetVertexBuffers(0, 1, &vbuf, &stride, &offset);
    ctx->IASetInputLayout(layout);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(vs, nullptr, 0);
    ctx->VSSetConstantBuffers(0, 1, &cbuf);
    ctx->PSSetShader(ps, nullptr, 0);
    ctx->PSSetShaderResources(0, 1, &srv);
    ctx->PSSetSamplers(0, 1, &smp);
    ctx->Draw(6, 0);
    ctx->CopyResource(staging, rt);
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m))) { std::printf("FAIL map\n"); return 1; }
    unsigned maxA = 0, cnt = 0;
    unsigned long long sumA = 0;
    for (UINT y = 0; y < 512; ++y)
        for (UINT x = 0; x < 512; ++x) {
            const unsigned a = ((const unsigned char *)m.pData)[y * m.RowPitch + x * 4 + 3];
            if (a) { ++cnt; sumA += a; if (a > maxA) maxA = a; }
        }
    std::printf("%s v%d: covered=%u maxA=%u meanA=%.1f", warp ? "warp" : "hw", variant, cnt, maxA, cnt ? (double)sumA / cnt : 0.0);
    // Inside the quad (pixels x 12..307, y 0..149): RGBA of a few points.
    const int pts[][2] = {{60, 30}, {150, 70}, {290, 140}};
    for (const auto &pt : pts) {
        const unsigned char *p = (const unsigned char *)m.pData + pt[1] * m.RowPitch + pt[0] * 4;
        std::printf(" (%d,%d)=RGBA(%u,%u,%u,%u)", pt[0], pt[1], p[2], p[1], p[0], p[3]);
    }
    std::printf("\n");
    ctx->Unmap(staging, 0);
    return 0;
}
