/* SPDX-License-Identifier: GPL-2.0-or-later */
// Headless D3D11 check of texture/sampler slot pairing on the sunxi GPU.
// D3D10+ binds shader resources (t#) and samplers (s#) independently, and a
// shader may sample any texture with any sampler. Each case renders 128x128
// on the Allwinner adapter and on WARP and compares the pixels.
//
// Cases (two 4x4 textures A, B; s0 = point/clamp, s1 = linear/wrap,
// s2 = point/border red; coordinates run from -0.5 to 1.5 so addressing
// shows):
//   same     A with s0, B with s1             (t == s: the easy case)
//   cross    A with s1, B with s0             (t != s)
//   shared   A and B both with s0
//   twosamp  B with s0 and with s1
//   high     A bound at t5 with s2, B at t3 with s0
//   alpha    an A8_UNORM texture (DWM's masks) at t0 with s1, plus B with s0
//
// usage: g1-d3d-sampslot.exe [case]   (default: all cases)
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <cstdio>
#include <cstdlib>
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
    "  o.pos = float4(c * float2(2, -2) + float2(-1, 1), 0, 1); o.uv = c * 2 - 0.5; return o;\n"
    "}\n";

struct Case {
    const char *name;
    const char *ps;
    UINT slotA, slotB;   // t# of texture A and B
    bool alphaA;         // A is A8_UNORM
};

#define PS_HEAD(a, b) \
    "Texture2D A : register(t" #a "); Texture2D B : register(t" #b ");\n" \
    "SamplerState s0 : register(s0); SamplerState s1 : register(s1); SamplerState s2 : register(s2);\n" \
    "float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {\n"

static const Case kCases[] = {
    {"same", PS_HEAD(0, 1) "  return A.Sample(s0, uv) * 0.5 + B.Sample(s1, uv) * 0.5;\n}\n", 0, 1},
    {"cross", PS_HEAD(0, 1) "  return A.Sample(s1, uv) * 0.5 + B.Sample(s0, uv) * 0.5;\n}\n", 0, 1},
    {"shared", PS_HEAD(0, 1) "  return A.Sample(s0, uv) * 0.5 + B.Sample(s0, uv * 0.5) * 0.5;\n}\n", 0, 1},
    {"twosamp", PS_HEAD(0, 1) "  return B.Sample(s0, uv) * 0.5 + B.Sample(s1, uv) * 0.5;\n}\n", 0, 1},
    {"high", PS_HEAD(5, 3) "  return A.Sample(s2, uv) * 0.5 + B.Sample(s0, uv) * 0.5;\n}\n", 5, 3},
    {"alpha", PS_HEAD(0, 1) "  float4 m = A.Sample(s1, uv);\n"
                            "  return float4(m.rgb, 0) + B.Sample(s0, uv) * m.a;\n}\n", 0, 1, true},
};

static bool render(IDXGIAdapter *adapter, const Case &c, std::vector<unsigned char> &out)
{
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
    ID3D11Device *dev = nullptr;
    ID3D11DeviceContext *ctx = nullptr;
    HRESULT hr = D3D11CreateDevice(adapter, adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_WARP, nullptr, 0,
                                   levels, 2, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    if (FAILED(hr)) { std::printf("FAIL device 0x%08lx\n", (unsigned long)hr); return false; }
    ID3DBlob *vsb = nullptr, *psb = nullptr, *err = nullptr;
    if (FAILED(D3DCompile(kVs, std::strlen(kVs), "vs", nullptr, nullptr, "main", "vs_4_0", 0, 0, &vsb, &err)) ||
        FAILED(D3DCompile(c.ps, std::strlen(c.ps), "ps", nullptr, nullptr, "main", "ps_4_0", 0, 0, &psb, &err))) {
        std::printf("FAIL compile %s\n", err ? (const char *)err->GetBufferPointer() : "");
        return false;
    }
    ID3D11VertexShader *vs = nullptr;
    ID3D11PixelShader *ps = nullptr;
    dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs);
    dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps);

    // A: red/blue steps, B: green checker with a white corner
    unsigned char a[4 * 4 * 4], b[4 * 4 * 4];
    for (UINT y = 0; y < 4; ++y)
        for (UINT x = 0; x < 4; ++x) {
            unsigned char *p = &a[(y * 4 + x) * 4], *q = &b[(y * 4 + x) * 4];
            p[0] = (unsigned char)(x * 85); p[1] = 0; p[2] = (unsigned char)(y * 85); p[3] = 255;
            const bool on = ((x ^ y) & 1) != 0, corner = x == 3 && y == 0;
            q[0] = corner ? 255 : 0; q[1] = on || corner ? 255 : 40; q[2] = corner ? 255 : 0; q[3] = 255;
        }
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = 4; td.Height = 4; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA ia = {a, 16, 0}, ib = {b, 16, 0};
    ID3D11Texture2D *ta = nullptr, *tb = nullptr;
    unsigned char a8[4 * 4];
    for (UINT i = 0; i < 16; ++i) a8[i] = (unsigned char)(i * 17);
    D3D11_SUBRESOURCE_DATA ia8 = {a8, 4, 0};
    if (c.alphaA) {
        D3D11_TEXTURE2D_DESC ad = td;
        ad.Format = DXGI_FORMAT_A8_UNORM;
        hr = dev->CreateTexture2D(&ad, &ia8, &ta);
        if (FAILED(hr)) { std::printf("FAIL A8 texture 0x%08lx\n", (unsigned long)hr); return false; }
    } else {
        dev->CreateTexture2D(&td, &ia, &ta);
    }
    dev->CreateTexture2D(&td, &ib, &tb);
    ID3D11ShaderResourceView *va = nullptr, *vb = nullptr;
    dev->CreateShaderResourceView(ta, nullptr, &va);
    dev->CreateShaderResourceView(tb, nullptr, &vb);

    ID3D11SamplerState *smp[3] = {};
    D3D11_SAMPLER_DESC sd = {};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    dev->CreateSamplerState(&sd, &smp[0]);
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
    dev->CreateSamplerState(&sd, &smp[1]);
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_BORDER;
    sd.BorderColor[0] = 1.0f; sd.BorderColor[3] = 1.0f;
    dev->CreateSamplerState(&sd, &smp[2]);

    const UINT RT = 128;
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
    ctx->PSSetShader(ps, nullptr, 0);
    ctx->PSSetShaderResources(c.slotA, 1, &va);
    ctx->PSSetShaderResources(c.slotB, 1, &vb);
    ctx->PSSetSamplers(0, 3, smp);
    ctx->Draw(4, 0);
    ctx->CopyResource(staging, rt);
    D3D11_MAPPED_SUBRESOURCE m;
    hr = ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m);
    if (FAILED(hr) || !m.pData) { std::printf("FAIL Map 0x%08lx\n", (unsigned long)hr); return false; }
    out.resize(RT * RT * 4);
    for (UINT y = 0; y < RT; ++y)
        std::memcpy(&out[y * RT * 4], (const unsigned char *)m.pData + y * m.RowPitch, RT * 4);
    ctx->Unmap(staging, 0);
    ctx->Release();
    dev->Release();
    return true;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    IDXGIAdapter *adapter = findAdapter(L"Allwinner");
    if (!adapter) { std::printf("FAIL no Allwinner adapter\n"); return 1; }
    int failed = 0;
    for (const Case &c : kCases) {
        if (argc > 1 && std::strcmp(argv[1], c.name)) continue;
        std::vector<unsigned char> hw, warp;
        if (!render(adapter, c, hw) || !render(nullptr, c, warp)) { ++failed; continue; }
        unsigned bad = 0, maxd = 0, first = ~0u;
        for (size_t i = 0; i < hw.size(); i += 4) {
            unsigned d = 0;
            for (int k = 0; k < 4; ++k) {
                const unsigned e = (unsigned)std::abs((int)hw[i + k] - (int)warp[i + k]);
                if (e > d) d = e;
            }
            if (d > maxd) maxd = d;
            if (d > 2) { ++bad; if (first == ~0u) first = (unsigned)(i / 4); }
        }
        if (bad) {
            ++failed;
            std::printf("%-8s FAIL %u/%u pixels differ (max %u), first (%u,%u) hw %u,%u,%u warp %u,%u,%u\n",
                        c.name, bad, (unsigned)(hw.size() / 4), maxd, first % 128, first / 128,
                        hw[first * 4], hw[first * 4 + 1], hw[first * 4 + 2],
                        warp[first * 4], warp[first * 4 + 1], warp[first * 4 + 2]);
        } else {
            std::printf("%-8s PASS (max diff %u)\n", c.name, maxd);
        }
    }
    return failed ? 1 : 0;
}
