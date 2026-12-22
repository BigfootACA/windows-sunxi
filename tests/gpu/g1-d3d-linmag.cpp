/* SPDX-License-Identifier: GPL-2.0-or-later */
// Headless D3D11 check that linear magnification still filters on the sunxi
// GPU when the same shader also does a texel fetch (Texture2D.Load), as
// DWM's backdrop shaders do. An 8x8 texture is stretched over 256x256 with a
// linear sampler; the result is compared with WARP's output pixel by pixel.
//
// usage: g1-d3d-linmag.exe hw|warp [load]   (load: also Load() a 2nd texture)
// Writes linmag-<hw|warp>.raw (256*256*4) to the current directory.
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <cstdio>
#include <cstdlib>
#include <cmath>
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
    "struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
    "V main(uint id : SV_VertexID) {\n"
    "  V o; float2 c = float2(id & 1, id >> 1);\n"
    "  o.pos = float4(c * float2(2, -2) + float2(-1, 1), 0, 1); o.uv = c; return o;\n"
    "}\n";
static const char *kPsSample =
    "Texture2D t : register(t0); SamplerState s : register(s0);\n"
    "float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {\n"
    "  return t.Sample(s, uv);\n"
    "}\n";
static const char *kPsSampleLoad =
    "Texture2D t : register(t0); Texture2D n : register(t1); SamplerState s : register(s0);\n"
    "float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {\n"
    "  float4 noise = n.Load(int3(int2(pos.xy) & 7, 0));\n"
    "  return t.Sample(s, uv) + noise * 0.0;\n"
    "}\n";

int main(int argc, char **argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    const bool warp = argc > 1 && !std::strcmp(argv[1], "warp");
    const bool withLoad = argc > 2 && !std::strcmp(argv[2], "load");
    // f16: the source is R16G16B16A16_FLOAT (DWM's scRGB backdrops) instead of RGBA8
    const bool f16 = argc > 2 && !std::strcmp(argv[2], "f16");
    IDXGIAdapter *adapter = warp ? nullptr : findAdapter(L"Allwinner");
    if (!warp && !adapter) { std::printf("FAIL no Allwinner adapter\n"); return 1; }
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
    ID3D11Device *dev = nullptr;
    ID3D11DeviceContext *ctx = nullptr;
    HRESULT hr = D3D11CreateDevice(adapter, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
                                   levels, 2, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    if (FAILED(hr)) { std::printf("FAIL device 0x%08lx\n", (unsigned long)hr); return 1; }
    const char *ps = withLoad ? kPsSampleLoad : kPsSample;
    ID3DBlob *vsb = nullptr, *psb = nullptr, *err = nullptr;
    if (FAILED(D3DCompile(kVs, std::strlen(kVs), "vs", nullptr, nullptr, "main", "vs_4_0", 0, 0, &vsb, &err)) ||
        FAILED(D3DCompile(ps, std::strlen(ps), "ps", nullptr, nullptr, "main", "ps_4_0", 0, 0, &psb, &err))) {
        std::printf("FAIL compile %s\n", err ? (const char *)err->GetBufferPointer() : "");
        return 1;
    }
    ID3D11VertexShader *vs = nullptr;
    ID3D11PixelShader *pso = nullptr;
    dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs);
    dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &pso);

    /* 8x8 source with strong per-texel steps */
    std::vector<unsigned char> src(8 * 8 * 4);
    for (UINT y = 0; y < 8; ++y)
        for (UINT x = 0; x < 8; ++x) {
            unsigned char *p = &src[(y * 8 + x) * 4];
            p[0] = (unsigned char)(x * 36); p[1] = (unsigned char)(y * 36); p[2] = (unsigned char)(((x + y) & 1) * 255); p[3] = 255;
        }
    // the same pattern as half floats (value / 255) for the f16 mode
    auto toHalf = [](float f) -> unsigned short {
        if (f <= 0.0f) return 0;
        int e;
        const float m = std::frexp(f, &e);   // f = m * 2^e, m in [0.5, 1)
        const int he = e - 1 + 15;
        const unsigned mant = (unsigned)((m * 2.0f - 1.0f) * 1024.0f + 0.5f);
        return (unsigned short)((he << 10) | (mant & 0x3ff));
    };
    std::vector<unsigned short> src16(8 * 8 * 4);
    for (size_t i = 0; i < src.size(); ++i) src16[i] = toHalf(src[i] / 255.0f);
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = 8; td.Height = 8; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = f16 ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init = {f16 ? (const void *)src16.data() : (const void *)src.data(), f16 ? 8u * 8u : 8u * 4u, 0};
    ID3D11Texture2D *tex = nullptr, *noise = nullptr;
    dev->CreateTexture2D(&td, &init, &tex);
    dev->CreateTexture2D(&td, &init, &noise);
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;   // render target / readback stay RGBA8
    ID3D11ShaderResourceView *srv[2] = {};
    dev->CreateShaderResourceView(tex, nullptr, &srv[0]);
    dev->CreateShaderResourceView(noise, nullptr, &srv[1]);
    D3D11_SAMPLER_DESC sd = {};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    ID3D11SamplerState *smp = nullptr;
    dev->CreateSamplerState(&sd, &smp);

    const UINT RT = 256;
    td.Width = RT; td.Height = RT; td.BindFlags = D3D11_BIND_RENDER_TARGET;
    ID3D11Texture2D *rt = nullptr;
    dev->CreateTexture2D(&td, nullptr, &rt);
    ID3D11RenderTargetView *rtv = nullptr;
    dev->CreateRenderTargetView(rt, nullptr, &rtv);
    td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D *staging = nullptr;
    dev->CreateTexture2D(&td, nullptr, &staging);

    ctx->OMSetRenderTargets(1, &rtv, nullptr);
    D3D11_VIEWPORT vp = {0, 0, (float)RT, (float)RT, 0, 1};
    ctx->RSSetViewports(1, &vp);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    ctx->VSSetShader(vs, nullptr, 0);
    ctx->PSSetShader(pso, nullptr, 0);
    ctx->PSSetShaderResources(0, 2, srv);
    ctx->PSSetSamplers(0, 1, &smp);
    ctx->Draw(4, 0);
    ctx->CopyResource(staging, rt);
    D3D11_MAPPED_SUBRESOURCE m;
    hr = ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m);
    if (FAILED(hr) || !m.pData) { std::printf("FAIL Map 0x%08lx\n", (unsigned long)hr); return 1; }
    /* count distinct red values along row 128: nearest gives 8, linear ~200+ */
    unsigned distinct = 0;
    int last = -1;
    std::vector<unsigned char> out(RT * RT * 4);
    for (UINT y = 0; y < RT; ++y)
        std::memcpy(&out[y * RT * 4], (const unsigned char *)m.pData + y * m.RowPitch, RT * 4);
    for (UINT x = 0; x < RT; ++x) {
        const int r = out[(128 * RT + x) * 4];
        if (r != last) { ++distinct; last = r; }
    }
    ctx->Unmap(staging, 0);
    char name[64];
    std::snprintf(name, sizeof(name), "linmag-%s%s.raw", warp ? "warp" : "hw", withLoad ? "-load" : "");
    FILE *f = std::fopen(name, "wb");
    if (f) { std::fwrite(out.data(), 1, out.size(), f); std::fclose(f); }
    std::printf("%s%s: %u distinct red steps along row 128 (nearest ~8, linear ~200) -> %s\n",
                warp ? "warp" : "hw", withLoad ? " +load" : "", distinct, name);
    return 0;
}
