/* SPDX-License-Identifier: GPL-2.0-or-later */
// Headless D3D11 repro of D2D's instanced glyph pixel shader on the sunxi GPU
// or WARP. The shader has the same arithmetic as the PS Task Manager uses
// (TGSI of p3088_ps_...d4a788):
//   c   = ftoi(texcoord.xy)                 (linear varying)
//   x   = (c.x + p.x) >> 3                  (p = flat uint3 varying)
//   idx = c.y * p.y + x
//   v   = glyphs.Load(idx)                  (R8_UINT buffer, 512 KiB)
//   out = lut.Load(int3(v, p.z, 0))         (256 x 80 lookup texture)
// Each instance draws a w x h quad with its own p; the p.x values span the
// whole buffer so large bit offsets are exercised. Prints wrong pixels per
// instance against a CPU reference.
//
// usage: g1-d3d-glyphps.exe hw|warp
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

/* Per instance: q = (x, y, w, h) in pixels, p = (bit offset, stride, lut row). */
static const char *kVs =
    "Buffer<uint4> quads : register(t0);\n"
    "Buffer<uint4> params : register(t1);\n"
    "struct V { float4 pos : SV_Position; float2 uv : TEXCOORD1; nointerpolation uint3 p : TEXCOORD2; };\n"
    "V main(uint id : SV_VertexID, uint inst : SV_InstanceID) {\n"
    "  uint4 q = quads.Load(inst);\n"
    "  float2 corner = float2(id & 1, id >> 1);\n"
    "  float2 px = float2(q.xy) + corner * float2(q.zw);\n"
    "  V o;\n"
    "  o.pos = float4(px.x / 512.0 * 2.0 - 1.0, 1.0 - px.y / 512.0 * 2.0, 0, 1);\n"
    "  o.uv = corner * float2(q.zw);\n"
    "  o.p = params.Load(inst).xyz;\n"
    "  return o;\n"
    "}\n";
static const char *kPs =
    "Buffer<uint> glyphs : register(t0);\n"
    "Texture2D<uint4> lut : register(t1);\n"
    "struct V { float4 pos : SV_Position; float2 uv : TEXCOORD1; nointerpolation uint3 p : TEXCOORD2; };\n"
    "uint4 main(V i) : SV_Target {\n"
    "  int2 c = int2(i.uv);\n"
    "  int x = (c.x + int(i.p.x)) >> 3;\n"
    "  uint idx = uint(c.y) * i.p.y + uint(x);\n"
    "  uint v = glyphs.Load(int(idx));\n"
    "  return lut.Load(int3(v, i.p.z, 0));\n"
    "}\n";
/* lut mode: lut.Load(c) directly (quads are 40x24, inside the 256x80 lut) */
static const char *kPsLut =
    "Texture2D<uint4> lut : register(t1);\n"
    "struct V { float4 pos : SV_Position; float2 uv : TEXCOORD1; nointerpolation uint3 p : TEXCOORD2; };\n"
    "uint4 main(V i) : SV_Target {\n"
    "  int2 c = int2(i.uv);\n"
    "  return lut.Load(int3(c.x + int(i.p.z), c.y + int(i.p.z) % 40, 0));\n"
    "}\n";
/* buf mode: the index and the byte read: (v, idx, idx >> 8, idx >> 16) */
static const char *kPsBuf =
    "Buffer<uint> glyphs : register(t0);\n"
    "struct V { float4 pos : SV_Position; float2 uv : TEXCOORD1; nointerpolation uint3 p : TEXCOORD2; };\n"
    "uint4 main(V i) : SV_Target {\n"
    "  int2 c = int2(i.uv);\n"
    "  int x = (c.x + int(i.p.x)) >> 3;\n"
    "  uint idx = uint(c.y) * i.p.y + uint(x);\n"
    "  return uint4(glyphs.Load(int(idx)), idx, idx >> 8, idx >> 16);\n"
    "}\n";
/* raw mode: the received varyings themselves: (p.y, p.z, c.x, c.y) */
static const char *kPsRaw =
    "struct V { float4 pos : SV_Position; float2 uv : TEXCOORD1; nointerpolation uint3 p : TEXCOORD2; };\n"
    "uint4 main(V i) : SV_Target {\n"
    "  int2 c = int2(i.uv);\n"
    "  return uint4(i.p.y, i.p.z, uint(c.x), uint(c.y));\n"
    "}\n";

static unsigned char lutval(UINT x, UINT y, UINT c)
{
    const unsigned char v[4] = {(unsigned char)x, (unsigned char)y, (unsigned char)(x ^ (y * 3)), 255};
    return v[c];
}

int main(int argc, char **argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    const bool warp = argc > 1 && !std::strcmp(argv[1], "warp");
    const bool raw = argc > 2 && !std::strcmp(argv[2], "raw");
    const bool lutm = argc > 2 && !std::strcmp(argv[2], "lut");
    const bool bufm = argc > 2 && !std::strcmp(argv[2], "buf");
    const char *psSrc = raw ? kPsRaw : lutm ? kPsLut : bufm ? kPsBuf : kPs;
    IDXGIAdapter *adapter = warp ? nullptr : findAdapter(L"PowerVR");
    if (!warp && !adapter) { std::printf("FAIL no Allwinner adapter\n"); return 1; }
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
    ID3D11Device *dev = nullptr;
    ID3D11DeviceContext *ctx = nullptr;
    HRESULT hr = D3D11CreateDevice(adapter, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
                                   levels, 2, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    if (FAILED(hr)) { std::printf("FAIL device 0x%08lx\n", (unsigned long)hr); return 1; }
    ID3DBlob *vsb = nullptr, *psb = nullptr, *err = nullptr;
    if (FAILED(D3DCompile(kVs, std::strlen(kVs), "vs", nullptr, nullptr, "main", "vs_4_0", 0, 0, &vsb, &err)) ||
        FAILED(D3DCompile(psSrc, std::strlen(psSrc), "ps", nullptr, nullptr, "main", "ps_4_0", 0, 0, &psb, &err))) {
        std::printf("FAIL compile %s\n", err ? (const char *)err->GetBufferPointer() : "");
        return 1;
    }
    ID3D11VertexShader *vs = nullptr;
    ID3D11PixelShader *ps = nullptr;
    dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs);
    dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps);

    /* glyph data */
    const UINT GSIZE = 524288;
    std::vector<unsigned char> gdata(GSIZE);
    unsigned seed = 7;
    for (auto &b : gdata) b = (unsigned char)((seed = seed * 1103515245u + 12345u) >> 16);
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = GSIZE; bd.BindFlags = D3D11_BIND_SHADER_RESOURCE; bd.Usage = D3D11_USAGE_DEFAULT;
    D3D11_SUBRESOURCE_DATA init = {gdata.data(), 0, 0};
    ID3D11Buffer *gbuf = nullptr;
    dev->CreateBuffer(&bd, &init, &gbuf);
    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = DXGI_FORMAT_R8_UINT; sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    sd.Buffer.NumElements = GSIZE;
    ID3D11ShaderResourceView *gsrv = nullptr;
    dev->CreateShaderResourceView(gbuf, &sd, &gsrv);

    /* lookup texture 256 x 80 */
    std::vector<unsigned char> ldata(256 * 80 * 4);
    for (UINT y = 0; y < 80; ++y)
        for (UINT x = 0; x < 256; ++x)
            for (UINT c = 0; c < 4; ++c) ldata[(y * 256 + x) * 4 + c] = lutval(x, y, c);
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = 256; td.Height = 80; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UINT; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA linit = {ldata.data(), 256 * 4, 0};
    ID3D11Texture2D *lut = nullptr;
    dev->CreateTexture2D(&td, &linit, &lut);
    ID3D11ShaderResourceView *lsrv = nullptr;
    dev->CreateShaderResourceView(lut, nullptr, &lsrv);

    /* instances: 8 x 8 grid of 40 x 24 quads; bit offsets spread over the buffer */
    const UINT N = 64, QW = 40, QH = 24, STRIDE = 96;
    std::vector<UINT> quads(N * 4), params(N * 4);
    for (UINT k = 0; k < N; ++k) {
        quads[k * 4 + 0] = (k % 8) * 60 + 8;
        quads[k * 4 + 1] = (k / 8) * 60 + 8;
        quads[k * 4 + 2] = QW;
        quads[k * 4 + 3] = QH;
        /* byte base k * 8000 (up to ~504000) -> bit offset; plus an odd bit phase */
        params[k * 4 + 0] = (k * 8000u) * 8u + (k % 8);
        params[k * 4 + 1] = STRIDE;
        params[k * 4 + 2] = k % 80;
        params[k * 4 + 3] = 0;
    }
    ID3D11ShaderResourceView *qsrv = nullptr, *psrv = nullptr;
    for (int b = 0; b < 2; ++b) {
        D3D11_BUFFER_DESC qd = {};
        qd.ByteWidth = N * 16; qd.BindFlags = D3D11_BIND_SHADER_RESOURCE; qd.Usage = D3D11_USAGE_DEFAULT;
        D3D11_SUBRESOURCE_DATA qi = {b ? params.data() : quads.data(), 0, 0};
        ID3D11Buffer *qb = nullptr;
        dev->CreateBuffer(&qd, &qi, &qb);
        D3D11_SHADER_RESOURCE_VIEW_DESC qs = {};
        qs.Format = DXGI_FORMAT_R32G32B32A32_UINT; qs.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        qs.Buffer.NumElements = N;
        dev->CreateShaderResourceView(qb, &qs, b ? &psrv : &qsrv);
    }

    const UINT RT = 512;
    td.Width = RT; td.Height = RT; td.Format = DXGI_FORMAT_R8G8B8A8_UINT; td.BindFlags = D3D11_BIND_RENDER_TARGET;
    ID3D11Texture2D *rt = nullptr;
    dev->CreateTexture2D(&td, nullptr, &rt);
    ID3D11RenderTargetView *rtv = nullptr;
    dev->CreateRenderTargetView(rt, nullptr, &rtv);
    td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D *staging = nullptr;
    dev->CreateTexture2D(&td, nullptr, &staging);

    const UINT zero[4] = {0, 0, 0, 0};
    ctx->ClearRenderTargetView(rtv, (const float *)zero);
    ctx->OMSetRenderTargets(1, &rtv, nullptr);
    D3D11_VIEWPORT vp = {0, 0, (float)RT, (float)RT, 0, 1};
    ctx->RSSetViewports(1, &vp);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    ctx->VSSetShader(vs, nullptr, 0);
    ctx->PSSetShader(ps, nullptr, 0);
    ID3D11ShaderResourceView *vsr[2] = {qsrv, psrv}, *psr[2] = {gsrv, lsrv};
    ctx->VSSetShaderResources(0, 2, vsr);
    ctx->PSSetShaderResources(0, 2, psr);
    ctx->DrawInstanced(4, N, 0, 0);
    ctx->CopyResource(staging, rt);
    D3D11_MAPPED_SUBRESOURCE m;
    hr = ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m);
    if (FAILED(hr) || !m.pData) { std::printf("FAIL Map READ 0x%08lx\n", (unsigned long)hr); return 1; }

    unsigned badInst = 0;
    for (UINT k = 0; k < N; ++k) {
        unsigned bad = 0, fx = 0, fy = 0;
        unsigned char got[4] = {}, want[4] = {};
        for (UINT y = 0; y < QH; ++y)
            for (UINT x = 0; x < QW; ++x) {
                const UINT X = quads[k * 4] + x, Y = quads[k * 4 + 1] + y;
                const int cx = (int)x, cy = (int)y;   /* uv at pixel centre = x + 0.5 -> ftoi = x */
                const int xb = (cx + (int)params[k * 4]) >> 3;
                const UINT idx = (UINT)cy * params[k * 4 + 1] + (UINT)xb;
                const UINT v = idx < GSIZE ? gdata[idx] : 0;
                unsigned char e[4];
                for (UINT c = 0; c < 4; ++c) e[c] = lutval(v, params[k * 4 + 2], c);
                if (raw) { e[0] = (unsigned char)params[k * 4 + 1]; e[1] = (unsigned char)params[k * 4 + 2]; e[2] = (unsigned char)x; e[3] = (unsigned char)y; }
                if (lutm) { const UINT z = params[k * 4 + 2]; for (UINT c = 0; c < 4; ++c) e[c] = lutval(x + z, y + z % 40, c); }
                if (bufm) { e[0] = (unsigned char)v; e[1] = (unsigned char)idx; e[2] = (unsigned char)(idx >> 8); e[3] = (unsigned char)(idx >> 16); }
                const unsigned char *g = (const unsigned char *)m.pData + Y * m.RowPitch + X * 4;
                if (std::memcmp(g, e, 4)) {
                    if (!bad) { fx = x; fy = y; std::memcpy(got, g, 4); std::memcpy(want, e, 4); }
                    ++bad;
                }
            }
        if (bad) {
            ++badInst;
            if (badInst <= 12)
                std::printf("inst %2u bitoff=%u: %u/%u bad, first (%u,%u) got %02x%02x%02x%02x want %02x%02x%02x%02x\n",
                            k, params[k * 4], bad, QW * QH, fx, fy, got[0], got[1], got[2], got[3],
                            want[0], want[1], want[2], want[3]);
        }
    }
    ctx->Unmap(staging, 0);
    std::printf("%s: %u/%u instances wrong\n", warp ? "warp" : "hw", badInst, N);
    return badInst ? 3 : 0;
}
