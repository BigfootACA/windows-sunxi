/* SPDX-License-Identifier: GPL-2.0-or-later */
// Headless D3D11 reproduction of Direct2D's large-glyph draw, which renders
// non-deterministically on the sunxi GPU:
//   slot 0, per vertex : 3 x R8_UINT at offsets 0/1/2, stride 3 (IMMUTABLE)
//   slot 1, per instance: R32G32_FLOAT, 3 x R32_UINT, 2 x R16_UINT, stride 24
//   DrawIndexedInstanced(180 indices, N instances), 16-bit indices.
// Each instance draws a fan of 60 triangles (a disc made of 61 vertices)
// at its own position; the vertex bytes encode angle/radius.
//
// usage: g1-d3d-instattr.exe hw|warp out.bmp [variant]
//   variant 0: as D2D (stride 3, R8_UINT x3)          (default)
//   variant 1: stride 4, R8_UINT x3 + pad
//   variant 2: stride 3, but the per-vertex buffer DYNAMIC (CPU-written)
//   variant 3: per-vertex attribs as one R8G8B8A8_UINT, stride 4
//   variant 4: as 0, but the VS fetches angle/radius from a Buffer<uint2> SRV
//              (DYNAMIC, NO_OVERWRITE-mapped), like D2D's glyph VS
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <d3dcompiler.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>

static const UINT W = 512, H = 256, SEG = 60, INST = 7;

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

#pragma pack(push, 1)
struct Inst { float x, y; UINT a, b, c; USHORT d, e; };
#pragma pack(pop)

int main(int argc, char **argv)
{
    if (argc < 3) { std::printf("usage: %s hw|warp out.bmp [variant]\n", argv[0]); return 2; }
    const bool warp = !std::strcmp(argv[1], "warp");
    const int variant = argc > 3 ? std::atoi(argv[3]) : 0;
    IDXGIAdapter *adapter = warp ? nullptr : findAdapter(L"Allwinner");
    if (!warp && !adapter) { std::printf("FAIL no Allwinner adapter\n"); return 1; }
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
    ID3D11Device *dev = nullptr;
    ID3D11DeviceContext *ctx = nullptr;
    CHECK(D3D11CreateDevice(adapter, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
                            levels, 2, D3D11_SDK_VERSION, &dev, nullptr, &ctx));

    // a = angle step (0..SEG), b = radius flag (0 centre / 255 rim), c = unused.
    const char srcSplit[] =
        "struct V { float4 p: SV_POSITION; float4 c: COLOR; };"
        "V vs(uint a: A, uint b: B, uint c: C, float2 o: OFS, uint ia: IA, uint ib: IB, uint ic: IC,"
        "     uint id: ID, uint ie: IE) {"
        "  float ang = a * (6.2831853 / 60.0); float r = b / 255.0 * 0.12 * (1 + (c & 1));"
        "  V v; v.p = float4(o.x + r * cos(ang), o.y + r * sin(ang) * 2, 0, 1);"
        "  v.c = float4(ia / 255.0, ib / 255.0, (ic + id + ie) / 255.0, 1); return v; }"
        "float4 ps(V i): SV_TARGET { return i.c; }";
    const char srcPacked[] =
        "struct V { float4 p: SV_POSITION; float4 c: COLOR; };"
        "V vs(uint4 abc: A, float2 o: OFS, uint ia: IA, uint ib: IB, uint ic: IC, uint id: ID, uint ie: IE) {"
        "  float ang = abc.x * (6.2831853 / 60.0); float r = abc.y / 255.0 * 0.12 * (1 + (abc.z & 1));"
        "  V v; v.p = float4(o.x + r * cos(ang), o.y + r * sin(ang) * 2, 0, 1);"
        "  v.c = float4(ia / 255.0, ib / 255.0, (ic + id + ie) / 255.0, 1); return v; }"
        "float4 ps(V i): SV_TARGET { return i.c; }";
    const char srcCbuf[] =
        "cbuffer T : register(b1) { float4 tab[250]; };"
        "struct V { float4 p: SV_POSITION; float4 c: COLOR; };"
        "V vs(uint a: A, uint b: B, uint c: C, float2 o: OFS, uint ia: IA, uint ib: IB, uint ic: IC,"
        "     uint id: ID, uint ie: IE) {"
        "  float4 t = tab[(ie / 2) * 30 + a % 7];"
        "  float ang = a * (6.2831853 / 60.0); float r = b / 255.0 * t.z * (1 + (c & 1));"
        "  V v; v.p = float4(t.x + r * cos(ang), t.y + r * sin(ang) * 2, 0, 1);"
        "  v.c = float4(ia / 255.0, ib / 255.0, t.w, 1); return v; }"
        "float4 ps(V i): SV_TARGET { return i.c; }";
    const char srcSampleCf[] =
        "Buffer<uint2> geo : register(t0);"
        "struct V { float4 p: SV_POSITION; float4 c: COLOR; };"
        "V vs(uint a: A, uint b: B, uint c: C, float2 o: OFS, uint ia: IA, uint ib: IB, uint ic: IC,"
        "     uint id: ID, uint ie: IE) {"
        "  uint2 g;"
        "  if (b != 0) { g = geo.Load(61 + a); } else { g = uint2(a, 0); }"
        "  float ang = g.x * (6.2831853 / 60.0); float r = g.y / 255.0 * 0.12 * (1 + (c & 1));"
        "  V v; v.p = float4(o.x + r * cos(ang), o.y + r * sin(ang) * 2, 0, 1);"
        "  v.c = float4(ia / 255.0, ib / 255.0, (ic + id + ie) / 255.0, 1); return v; }"
        "float4 ps(V i): SV_TARGET { return i.c; }";
    const char srcNan[] =
        "struct V { float4 p: SV_POSITION; float4 c: COLOR; };"
        "V vs(uint a: A, uint b: B, uint c: C, float2 o: OFS, uint ia: IA, uint ib: IB, uint ic: IC,"
        "     uint id: ID, uint ie: IE) {"
        "  V v;"
        "  if (b != 0 && (a % 9) == 4) { v.p = asfloat(uint4(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff)); v.c = 0; return v; }"
        "  float ang = a * (6.2831853 / 60.0); float r = b / 255.0 * 0.12 * (1 + (c & 1));"
        "  v.p = float4(o.x + r * cos(ang), o.y + r * sin(ang) * 2, 0, 1);"
        "  v.c = float4(ia / 255.0, ib / 255.0, (ic + id + ie) / 255.0, 1); return v; }"
        "float4 ps(V i): SV_TARGET { return i.c; }";
    const char srcChain[] =
        "Buffer<uint2> geo : register(t0);"
        "struct V { float4 p: SV_POSITION; float4 c: COLOR; };"
        "V vs(uint a: A, uint b: B, uint c: C, float2 o: OFS, uint ia: IA, uint ib: IB, uint ic: IC,"
        "     uint id: ID, uint ie: IE) {"
        "  uint2 g0 = geo.Load(a + (b ? 61 : 0));"
        "  uint2 g1 = geo.Load(g0.x + (g0.y ? 61 : 0));"
        "  uint2 g = geo.Load(g1.x + (g1.y ? 61 : 0));"
        "  float ang = g.x * (6.2831853 / 60.0); float r = g.y / 255.0 * 0.12 * (1 + (c & 1));"
        "  V v; v.p = float4(o.x + r * cos(ang), o.y + r * sin(ang) * 2, 0, 1);"
        "  v.c = float4(ia / 255.0, ib / 255.0, (ic + id + ie) / 255.0, 1); return v; }"
        "float4 ps(V i): SV_TARGET { return i.c; }";
    const char srcDiverge[] =
        "struct V { float4 p: SV_POSITION; float4 c: COLOR; };"
        "V vs(uint a: A, uint b: B, uint c: C, float2 o: OFS, uint ia: IA, uint ib: IB, uint ic: IC,"
        "     uint id: ID, uint ie: IE) {"
        "  V v; float r; float ang = a * (6.2831853 / 60.0);"
        "  if (b == 0) {"
        "    if (ia == 9999) { v.p = float4(-2, -2, 0, 1); v.c = 0; return v; }"
        "    r = 0;"
        "  } else {"
        "    uint m = (a * 7 + ib) % 5;"
        "    if (m == 3) { v.p = float4(o.x + 0.12 * cos(ang), o.y + 0.24 * sin(ang), 0, 1);"
        "                  v.c = float4(1, 0, 0, 1); return v; }"
        "    r = 0.12 * (1 + (c & 1));"
        "  }"
        "  v.p = float4(o.x + r * cos(ang), o.y + r * sin(ang) * 2, 0, 1);"
        "  v.c = float4(ia / 255.0, ib / 255.0, (ic + id + ie) / 255.0, 1); return v; }"
        "float4 ps(V i): SV_TARGET { return i.c; }";
    const char srcTexel[] =
        "Buffer<uint2> geo : register(t0);"
        "struct V { float4 p: SV_POSITION; float4 c: COLOR; };"
        "V vs(uint a: A, uint b: B, uint c: C, float2 o: OFS, uint ia: IA, uint ib: IB, uint ic: IC,"
        "     uint id: ID, uint ie: IE) {"
        "  uint2 g = geo.Load(BASE + a + (b ? 61 : 0));"
        "  float ang = g.x * (6.2831853 / 60.0); float r = g.y / 255.0 * 0.12 * (1 + (c & 1));"
        "  V v; v.p = float4(o.x + r * cos(ang), o.y + r * sin(ang) * 2, 0, 1);"
        "  v.c = float4(ia / 255.0, ib / 255.0, (ic + id + ie) / 255.0, 1); return v; }"
        "float4 ps(V i): SV_TARGET { return i.c; }";
    const char *src = variant == 11 ? srcChain : variant == 10 ? srcNan : variant == 9 ? srcSampleCf : variant == 8 ? srcTexel : variant == 7 ? srcCbuf : variant == 6 ? srcDiverge : variant >= 4 ? srcTexel : variant == 3 ? srcPacked : srcSplit;
    const size_t srcLen = variant == 11 ? sizeof(srcChain) - 1 : variant == 10 ? sizeof(srcNan) - 1 : variant == 9 ? sizeof(srcSampleCf) - 1 : variant == 8 ? sizeof(srcTexel) - 1 : variant == 7 ? sizeof(srcCbuf) - 1 : variant == 6 ? sizeof(srcDiverge) - 1 : variant >= 4 ? sizeof(srcTexel) - 1 : variant == 3 ? sizeof(srcPacked) - 1 : sizeof(srcSplit) - 1;
    ID3DBlob *vsCode = nullptr, *psCode = nullptr, *err = nullptr;
    const UINT texBase = (variant == 5 || variant == 8) ? 40000u : 0u;
    char baseStr[16];
    std::snprintf(baseStr, sizeof(baseStr), "%u", texBase);
    const D3D_SHADER_MACRO macros[] = {{"BASE", baseStr}, {nullptr, nullptr}};
    HRESULT hr = D3DCompile(src, srcLen, nullptr, macros, nullptr, "vs", "vs_4_0", 0, 0, &vsCode, &err);
    if (FAILED(hr)) { std::printf("vs: %s\n", err ? (const char *)err->GetBufferPointer() : "?"); return 1; }
    CHECK(D3DCompile(src, srcLen, nullptr, macros, nullptr, "ps", "ps_4_0", 0, 0, &psCode, nullptr));
    ID3D11VertexShader *vs = nullptr;
    ID3D11PixelShader *ps = nullptr;
    CHECK(dev->CreateVertexShader(vsCode->GetBufferPointer(), vsCode->GetBufferSize(), nullptr, &vs));
    CHECK(dev->CreatePixelShader(psCode->GetBufferPointer(), psCode->GetBufferSize(), nullptr, &ps));

    const UINT vstride = (variant == 1 || variant == 3) ? 4u : 3u;
    D3D11_INPUT_ELEMENT_DESC split[] = {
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
    D3D11_INPUT_ELEMENT_DESC packed[7];
    packed[0] = {"A", 0, DXGI_FORMAT_R8G8B8A8_UINT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0};
    for (int i = 0; i < 6; ++i) packed[1 + i] = split[3 + i];
    ID3D11InputLayout *layout = nullptr;
    if (variant == 3)
        CHECK(dev->CreateInputLayout(packed, 7, vsCode->GetBufferPointer(), vsCode->GetBufferSize(), &layout));
    else
        CHECK(dev->CreateInputLayout(split, 9, vsCode->GetBufferPointer(), vsCode->GetBufferSize(), &layout));

    // 61 vertices: 0 = centre, 1..60 = rim; 180 indices = 60 triangles.
    BYTE verts[61 * 4] = {};
    for (UINT i = 0; i <= SEG; ++i) {
        BYTE *v = verts + i * vstride;
        v[0] = (BYTE)(i ? i - 1 : 0);
        v[1] = (BYTE)(i ? 255 : 0);
        v[2] = (BYTE)(i & 1);
    }
    USHORT idx[SEG * 3];
    for (UINT t = 0; t < SEG; ++t) { idx[t * 3] = 0; idx[t * 3 + 1] = (USHORT)(1 + t); idx[t * 3 + 2] = (USHORT)(1 + (t + 1) % SEG); }
    Inst inst[INST];
    for (UINT i = 0; i < INST; ++i)
        inst[i] = {-0.8f + 0.26f * i, (i & 1) ? 0.3f : -0.3f, 40u + 30u * i, 200u - 20u * i, 10u * i, (USHORT)i, (USHORT)(2 * i)};

    D3D11_BUFFER_DESC bd{};
    D3D11_SUBRESOURCE_DATA init{};
    ID3D11Buffer *vb = nullptr, *ib = nullptr, *instBuf = nullptr;
    bd.ByteWidth = (SEG + 1) * vstride + (vstride == 3 ? 3 : 0); // D2D's buffer was 186 = 62 * 3
    bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    if (variant == 2) {
        bd.Usage = D3D11_USAGE_DYNAMIC; bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        CHECK(dev->CreateBuffer(&bd, nullptr, &vb));
        D3D11_MAPPED_SUBRESOURCE m{};
        CHECK(ctx->Map(vb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m));
        std::memcpy(m.pData, verts, bd.ByteWidth);
        ctx->Unmap(vb, 0);
    } else {
        bd.Usage = D3D11_USAGE_IMMUTABLE; init.pSysMem = verts;
        CHECK(dev->CreateBuffer(&bd, &init, &vb));
    }
    bd = {}; bd.ByteWidth = sizeof(idx); bd.Usage = D3D11_USAGE_IMMUTABLE; bd.BindFlags = D3D11_BIND_INDEX_BUFFER;
    init.pSysMem = idx;
    CHECK(dev->CreateBuffer(&bd, &init, &ib));
    bd = {}; bd.ByteWidth = 240012; bd.Usage = D3D11_USAGE_DYNAMIC; bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    CHECK(dev->CreateBuffer(&bd, nullptr, &instBuf));
    {
        D3D11_MAPPED_SUBRESOURCE m{};
        CHECK(ctx->Map(instBuf, 0, D3D11_MAP_WRITE_NO_OVERWRITE, 0, &m));
        std::memcpy(m.pData, inst, sizeof(inst));
        ctx->Unmap(instBuf, 0);
    }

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

    const float black[4] = {0, 0, 0, 1};
    ctx->ClearRenderTargetView(rtv, black);
    ctx->OMSetRenderTargets(1, &rtv, nullptr);
    D3D11_VIEWPORT vp{0, 0, (float)W, (float)H, 0, 1};
    ctx->RSSetViewports(1, &vp);
    ID3D11Buffer *bufs[2] = {vb, instBuf};
    UINT strides[2] = {vstride, (UINT)sizeof(Inst)}, offsets[2] = {0, 0};
    ctx->IASetVertexBuffers(0, 2, bufs, strides, offsets);
    ctx->IASetIndexBuffer(ib, DXGI_FORMAT_R16_UINT, 0);
    ctx->IASetInputLayout(layout);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    if (variant == 4 || variant == 9 || variant == 11) {
        // geo[a] = (a, 0) for centres, geo[61 + a] = (a, 255) for rim points.
        D3D11_BUFFER_DESC gd{};
        gd.ByteWidth = 524288; gd.Usage = D3D11_USAGE_DYNAMIC; gd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        gd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_VERTEX_BUFFER;
        ID3D11Buffer *geo = nullptr;
        CHECK(dev->CreateBuffer(&gd, nullptr, &geo));
        D3D11_MAPPED_SUBRESOURCE m{};
        CHECK(ctx->Map(geo, 0, D3D11_MAP_WRITE_DISCARD, 0, &m));
        UINT *g = (UINT *)m.pData;
        for (UINT a = 0; a < 61; ++a) { g[a * 2] = a; g[a * 2 + 1] = 0; g[(61 + a) * 2] = a; g[(61 + a) * 2 + 1] = 255; }
        ctx->Unmap(geo, 0);
        D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = DXGI_FORMAT_R32G32_UINT; sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        sd.Buffer.FirstElement = 0; sd.Buffer.NumElements = 524288 / 8;
        ID3D11ShaderResourceView *srv = nullptr;
        CHECK(dev->CreateShaderResourceView(geo, &sd, &srv));
        ctx->VSSetShaderResources(0, 1, &srv);
    }
    if (variant == 5 || variant == 8) {
        // Like D2D: write into a DYNAMIC buffer, GPU-copy into a DEFAULT
        // buffer at element 40000 (byte 320000), read through an SRV.
        D3D11_BUFFER_DESC gd{};
        gd.ByteWidth = 524288; gd.Usage = D3D11_USAGE_DYNAMIC; gd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        gd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        ID3D11Buffer *src = nullptr, *geo = nullptr;
        CHECK(dev->CreateBuffer(&gd, nullptr, &src));
        D3D11_MAPPED_SUBRESOURCE m{};
        CHECK(ctx->Map(src, 0, D3D11_MAP_WRITE_DISCARD, 0, &m));
        UINT *g = (UINT *)m.pData;
        const UINT so = variant == 8 ? texBase * 2 : 0u; /* variant 8: data already at its final offset */
        for (UINT a = 0; a < 61; ++a) { g[so + a * 2] = a; g[so + a * 2 + 1] = 0; g[so + (61 + a) * 2] = a; g[so + (61 + a) * 2 + 1] = 255; }
        ctx->Unmap(src, 0);
        gd.Usage = D3D11_USAGE_DEFAULT; gd.CPUAccessFlags = 0; gd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        CHECK(dev->CreateBuffer(&gd, nullptr, &geo));
        D3D11_BOX box{0, 0, 0, 122 * 8, 1, 1};
        if (variant == 8) ctx->CopyResource(geo, src);
        else ctx->CopySubresourceRegion(geo, 0, texBase * 8, 0, 0, src, 0, &box);
        D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = DXGI_FORMAT_R32G32_UINT; sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        sd.Buffer.FirstElement = 0; sd.Buffer.NumElements = 524288 / 8;
        ID3D11ShaderResourceView *srv = nullptr;
        CHECK(dev->CreateShaderResourceView(geo, &sd, &srv));
        ctx->VSSetShaderResources(0, 1, &srv);
    }
    if (variant == 7) {
        float tab[250][4];
        for (UINT j = 0; j < 250; ++j) {
            const UINT k = j / 30;
            tab[j][0] = -0.8f + 0.26f * k; tab[j][1] = (k & 1) ? 0.3f : -0.3f;
            tab[j][2] = 0.12f; tab[j][3] = (j % 30) / 30.0f;
        }
        D3D11_BUFFER_DESC cd{};
        cd.ByteWidth = sizeof(tab); cd.Usage = D3D11_USAGE_DEFAULT; cd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        ID3D11Buffer *cb = nullptr;
        CHECK(dev->CreateBuffer(&cd, nullptr, &cb));
        ctx->UpdateSubresource(cb, 0, nullptr, tab, 0, 0);
        ctx->VSSetConstantBuffers(1, 1, &cb);
    }
    ctx->VSSetShader(vs, nullptr, 0);
    ctx->PSSetShader(ps, nullptr, 0);
    ctx->DrawIndexedInstanced(SEG * 3, INST, 0, 0, 0);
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
    std::printf("%s variant=%d -> %s\n", warp ? "warp" : "hw", variant, f ? argv[2] : "bmp FAILED");
    return 0;
}
