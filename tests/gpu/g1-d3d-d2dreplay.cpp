/* SPDX-License-Identifier: GPL-2.0-or-later */
// Replays Direct2D's large-glyph draw on the sunxi GPU from buffers dumped
// by the UMD (SUNXI_DUMPDIR) with a hand translation of D2D's vertex shader
// (TGSI dumped by SUNXI_DRAWLOG), so the non-deterministic corruption can
// be bisected without Direct2D.
//
// usage: g1-d3d-d2dreplay.exe hw|warp out.bmp dumpdir draw [variant]
//   reads <dumpdir>\d<draw>_{ib,vb0,vb1,cb0,cb1,srv}.bin
//   variant 0: full shader; other values cut parts (see kVariants below).
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <d3dcompiler.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <vector>

static const UINT W = 1024, H = 512;

#define CHECK(expr) do { HRESULT hr_ = (expr); if (FAILED(hr_)) { \
    std::printf("FAIL %s = 0x%08lx (line %d)\n", #expr, (unsigned long)hr_, __LINE__); return 1; } } while (0)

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

static std::vector<BYTE> readFile(const char *dir, unsigned draw, const char *tag)
{
    char path[MAX_PATH];
    std::snprintf(path, sizeof(path), "%s\\d%u_%s.bin", dir, draw, tag);
    std::vector<BYTE> v;
    FILE *f = std::fopen(path, "rb");
    if (!f) return v;
    std::fseek(f, 0, SEEK_END);
    long n = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    v.resize(n > 0 ? (size_t)n : 0);
    if (n > 0) std::fread(v.data(), 1, (size_t)n, f);
    std::fclose(f);
    return v;
}

// Translation of D2D's glyph VS (TGSI instruction numbers in comments).
static const char kShader[] =
"Buffer<int>   s0 : register(t0);\n"
"Buffer<uint2> s1 : register(t1);\n"
"cbuffer C0 : register(b0) { float4 c0; };\n"
"cbuffer C1 : register(b1) { float4 c1[250]; };\n"
"struct V { float4 p : SV_POSITION; float4 c : COLOR; };\n"
"V vs(uint in0 : A, uint in1 : B, uint in2 : C, float2 in3 : OFS, uint in4 : IA,\n"
"     uint in5 : IB, uint in6 : IC, uint in7 : ID, uint in8 : IE)\n"
"{\n"
"  V o;\n"
"  uint t0x = in7 ? 0u : in2;                       /* 0-4 */\n"
"  uint t0y = in7 ? in1 : in0;\n"
"  bool t0z = (t0x == 0);                           /* 5 */\n"
"  uint t1x;\n"
"  if (t0x == 0) {                                  /* 6-12 */\n"
"#if CUT_SAMPLE0\n"
"    t1x = t0y + in6;\n"
"#else\n"
"    t1x = (uint)s0[t0y + in6];\n"
"#endif\n"
"  } else {\n"
"    t1x = t0y + in5;\n"
"  }\n"
"  uint y = t1x + in4;                              /* 13-14 */\n"
"  uint2 a = s1[y - 1];                             /* 15-17 */\n"
"  float t1xf = (float)a.x * 0.125, t1zf = (float)a.y * 0.125;\n"
"  uint2 b = s1[y];                                 /* 18-20 */\n"
"  float2 t2xy = float2((float)b.x, (float)b.y) * 0.125;\n"
"  uint2 c = s1[y + 1];                             /* 21-23 */\n"
"  float2 t2zw = float2((float)c.x, (float)c.y) * 0.125;\n"
"  float2 d1 = t2zw - t2xy;                         /* 24 */\n"
"  float r1 = rsqrt(dot(d1, d1));                   /* 25-27 */\n"
"  float2 t3 = float2(d1.y, d1.x) * r1;             /* 28 */\n"
"  bool same = (t1xf == t2xy.x) && (t1zf == t2xy.y);/* 29-30 */\n"
"  float4 t4; bool degen; float2 t2 = t2xy;\n"
"  if (t0x <= 1) {                                  /* 31-48 */\n"
"    bool zz = t0z && same;\n"
"    float2 d0 = t2xy - float2(t1xf, t1zf);\n"
"    float2 t4xy = d0 * rsqrt(dot(d0, d0));\n"
"    float2 n3 = float2(t3.x + t4xy.y, -t3.y - t4xy.x);\n"
"    degen = (dot(n3, n3) < 0.0001) || zz;\n"
"    t4 = float4(c1[in8].xyz, 1.0);\n"
"    t3 = -n3;\n"
"  } else {                                         /* 49-60 */\n"
"#if !CUT_RET\n"
"    if (same) { o.p = asfloat(uint4(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff)); o.c = 0; return o; }\n"
"#endif\n"
"    if (t0x == 3) t2 = t2zw;\n"
"    t4 = 0; degen = false; t3.y = -t3.y;\n"
"  }\n"
"  uint ix = in8 + 1;                               /* 61-64 */\n"
"  float2 pos = t2.y * c1[ix].zw + t2.x * c1[ix].xy + in3;\n"
"  if (!degen) {                                    /* 65-75 */\n"
"    float2 n = t3.y * c1[ix].zw + t3.x * c1[ix].xy;\n"
"    float w = rsqrt(dot(n, n)) * c1[in8].w;\n"
"    pos = n * w + pos;\n"
"  }\n"
"  o.p = float4(pos * c0.xz + c0.yw, 0.5, 1.0);     /* 76-77 */\n"
"  o.c = t4;                                        /* 78 */\n"
"  return o;\n"
"}\n"
"float4 ps(V i) : SV_TARGET { return i.c; }\n";

int main(int argc, char **argv)
{
    if (argc < 5) { std::printf("usage: %s hw|warp out.bmp dumpdir draw [variant]\n", argv[0]); return 2; }
    const bool warp = !std::strcmp(argv[1], "warp");
    const unsigned draw = (unsigned)std::atoi(argv[4]);
    const int variant = argc > 5 ? std::atoi(argv[5]) : 0;

    std::vector<BYTE> ib = readFile(argv[3], draw, "ib"), vb0 = readFile(argv[3], draw, "vb0"),
                      vb1 = readFile(argv[3], draw, "vb1"), cb0 = readFile(argv[3], draw, "cb0"),
                      cb1 = readFile(argv[3], draw, "cb1"), srv = readFile(argv[3], draw, "srv");
    if (ib.empty() || vb0.empty() || vb1.empty() || cb0.empty() || cb1.empty() || srv.empty()) {
        std::printf("FAIL missing dump files (ib %zu vb0 %zu vb1 %zu cb0 %zu cb1 %zu srv %zu)\n",
                    ib.size(), vb0.size(), vb1.size(), cb0.size(), cb1.size(), srv.size());
        return 1;
    }

    IDXGIAdapter *adapter = warp ? nullptr : findAdapter(L"Allwinner");
    if (!warp && !adapter) { std::printf("FAIL no Allwinner adapter\n"); return 1; }
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
    ID3D11Device *dev = nullptr;
    ID3D11DeviceContext *ctx = nullptr;
    CHECK(D3D11CreateDevice(adapter, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
                            levels, 2, D3D11_SDK_VERSION, &dev, nullptr, &ctx));

    const D3D_SHADER_MACRO macros[] = {
        {"CUT_SAMPLE0", (variant & 1) ? "1" : "0"},
        {"CUT_RET", (variant & 2) ? "1" : "0"},
        {nullptr, nullptr}};
    ID3DBlob *vsCode = nullptr, *psCode = nullptr, *err = nullptr;
    HRESULT hr = D3DCompile(kShader, sizeof(kShader) - 1, nullptr, macros, nullptr, "vs", "vs_4_0", 0, 0, &vsCode, &err);
    if (FAILED(hr)) { std::printf("vs: %s\n", err ? (const char *)err->GetBufferPointer() : "?"); return 1; }
    CHECK(D3DCompile(kShader, sizeof(kShader) - 1, nullptr, macros, nullptr, "ps", "ps_4_0", 0, 0, &psCode, nullptr));
    ID3D11VertexShader *vs = nullptr;
    ID3D11PixelShader *ps = nullptr;
    CHECK(dev->CreateVertexShader(vsCode->GetBufferPointer(), vsCode->GetBufferSize(), nullptr, &vs));
    CHECK(dev->CreatePixelShader(psCode->GetBufferPointer(), psCode->GetBufferSize(), nullptr, &ps));

    const D3D11_INPUT_ELEMENT_DESC elems[] = {
        {"A", 0, DXGI_FORMAT_R8_UINT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"B", 0, DXGI_FORMAT_R8_UINT, 0, 1, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"C", 0, DXGI_FORMAT_R8_UINT, 0, 2, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"OFS", 0, DXGI_FORMAT_R32G32_FLOAT, 1, 0, D3D11_INPUT_PER_INSTANCE_DATA, 1},
        {"IA", 0, DXGI_FORMAT_R32_UINT, 1, 8, D3D11_INPUT_PER_INSTANCE_DATA, 1},
        {"IB", 0, DXGI_FORMAT_R32_UINT, 1, 12, D3D11_INPUT_PER_INSTANCE_DATA, 1},
        {"IC", 0, DXGI_FORMAT_R32_UINT, 1, 16, D3D11_INPUT_PER_INSTANCE_DATA, 1},
        {"ID", 0, DXGI_FORMAT_R16_UINT, 1, 20, D3D11_INPUT_PER_INSTANCE_DATA, 1},
        {"IE", 0, DXGI_FORMAT_R16_UINT, 1, 22, D3D11_INPUT_PER_INSTANCE_DATA, 1},
    };
    ID3D11InputLayout *layout = nullptr;
    CHECK(dev->CreateInputLayout(elems, 9, vsCode->GetBufferPointer(), vsCode->GetBufferSize(), &layout));

    auto mkbuf = [&](const std::vector<BYTE> &data, UINT bind, ID3D11Buffer **out) {
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = (UINT)((data.size() + 15) & ~(size_t)15);
        bd.Usage = D3D11_USAGE_DEFAULT; bd.BindFlags = bind;
        std::vector<BYTE> padded(bd.ByteWidth, 0);
        std::memcpy(padded.data(), data.data(), data.size());
        D3D11_SUBRESOURCE_DATA init{padded.data(), 0, 0};
        return dev->CreateBuffer(&bd, &init, out);
    };
    ID3D11Buffer *ibuf = nullptr, *v0 = nullptr, *v1 = nullptr, *k0 = nullptr, *k1 = nullptr, *sb = nullptr;
    CHECK(mkbuf(ib, D3D11_BIND_INDEX_BUFFER, &ibuf));
    CHECK(mkbuf(vb0, D3D11_BIND_VERTEX_BUFFER, &v0));
    CHECK(mkbuf(vb1, D3D11_BIND_VERTEX_BUFFER, &v1));
    CHECK(mkbuf(cb0, D3D11_BIND_CONSTANT_BUFFER, &k0));
    CHECK(mkbuf(cb1, D3D11_BIND_CONSTANT_BUFFER, &k1));
    CHECK(mkbuf(srv, D3D11_BIND_SHADER_RESOURCE, &sb));
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    sd.Format = DXGI_FORMAT_R16_SINT; sd.Buffer.NumElements = (UINT)(srv.size() / 2);
    ID3D11ShaderResourceView *sv0 = nullptr, *sv1 = nullptr;
    CHECK(dev->CreateShaderResourceView(sb, &sd, &sv0));
    sd.Format = DXGI_FORMAT_R16G16_UINT; sd.Buffer.NumElements = (UINT)(srv.size() / 4);
    CHECK(dev->CreateShaderResourceView(sb, &sd, &sv1));

    D3D11_TEXTURE2D_DESC td{};
    td.Width = W; td.Height = H; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_RENDER_TARGET;
    ID3D11Texture2D *rt = nullptr, *staging = nullptr;
    CHECK(dev->CreateTexture2D(&td, nullptr, &rt));
    ID3D11RenderTargetView *rtv = nullptr;
    CHECK(dev->CreateRenderTargetView(rt, nullptr, &rtv));
    td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    CHECK(dev->CreateTexture2D(&td, nullptr, &staging));

    const float clear[4] = {0, 0.1f, 0.75f, 1};
    ctx->ClearRenderTargetView(rtv, clear);
    ctx->OMSetRenderTargets(1, &rtv, nullptr);
    D3D11_VIEWPORT vp{0, 0, (float)W, (float)H, 0, 1};
    ctx->RSSetViewports(1, &vp);
    ID3D11Buffer *vbs[2] = {v0, v1};
    UINT strides[2] = {3, 24}, offsets[2] = {0, 0};
    ctx->IASetVertexBuffers(0, 2, vbs, strides, offsets);
    ctx->IASetIndexBuffer(ibuf, DXGI_FORMAT_R16_UINT, 0);
    ctx->IASetInputLayout(layout);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11Buffer *cbs[2] = {k0, k1};
    ctx->VSSetConstantBuffers(0, 2, cbs);
    ID3D11ShaderResourceView *svs[2] = {sv0, sv1};
    ctx->VSSetShaderResources(0, 2, svs);
    ctx->VSSetShader(vs, nullptr, 0);
    ctx->PSSetShader(ps, nullptr, 0);
    const UINT indexCount = argc > 6 ? (UINT)std::atoi(argv[6]) : 180u;
    const UINT instances = argc > 7 ? (UINT)std::atoi(argv[7]) : 7u;
    ctx->DrawIndexedInstanced(indexCount, instances, 0, 0, 0);
    ctx->CopyResource(staging, rt);

    D3D11_MAPPED_SUBRESOURCE map{};
    CHECK(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &map));
    FILE *f = std::fopen(argv[2], "wb");
    if (f) {
        BITMAPFILEHEADER fh{}; BITMAPINFOHEADER ih{};
        fh.bfType = 0x4d42; fh.bfOffBits = sizeof(fh) + sizeof(ih); fh.bfSize = fh.bfOffBits + W * H * 4;
        ih.biSize = sizeof(ih); ih.biWidth = W; ih.biHeight = -(LONG)H; ih.biPlanes = 1; ih.biBitCount = 32;
        std::fwrite(&fh, sizeof(fh), 1, f); std::fwrite(&ih, sizeof(ih), 1, f);
        for (UINT y = 0; y < H; ++y) std::fwrite((const BYTE *)map.pData + y * map.RowPitch, W * 4, 1, f);
        std::fclose(f);
    }
    ctx->Unmap(staging, 0);
    std::printf("%s draw=%u variant=%d -> %s\n", warp ? "warp" : "hw", draw, variant, f ? argv[2] : "bmp FAILED");
    return 0;
}
