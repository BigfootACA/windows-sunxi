/* SPDX-License-Identifier: GPL-2.0-or-later */
// Headless D3D11 repro of AIO-Graphics-Test's "spin" cube on the sunxi GPU:
// R8G8B8A8 target, D24_UNORM_S8_UINT depth with LESS, CULL_NONE, a dynamic
// row_major float4x4 constant buffer and Draw(36). Writes a BMP and prints the
// number of pixels that differ from the clear colour.
//
// usage: g1-d3d-spincube.exe hw|warp out.bmp [variant] [frames]
//   variant bits: 1 = no depth buffer, 2 = D32_FLOAT depth,
//                 4 = DEFAULT cbuffer + UpdateSubresource, 8 = D16_UNORM depth
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <d3dcompiler.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>

static const UINT W = 320, H = 240;

#define CHECK(expr) do { HRESULT hr_ = (expr); if (FAILED(hr_)) { \
    std::printf("FAIL %s = 0x%08lx (line %d)\n", #expr, (unsigned long)hr_, __LINE__); return 1; } } while (0)

struct Mat4 { float m[16]; };

static Mat4 mul(const Mat4 &a, const Mat4 &b)
{
    Mat4 r;
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) {
            float s = 0;
            for (int k = 0; k < 4; ++k) s += a.m[i * 4 + k] * b.m[k * 4 + j];
            r.m[i * 4 + j] = s;
        }
    return r;
}

static Mat4 ident()
{
    Mat4 r = {};
    r.m[0] = r.m[5] = r.m[10] = r.m[15] = 1;
    return r;
}

static Mat4 rotY(float a)
{
    Mat4 r = ident();
    r.m[0] = std::cos(a); r.m[2] = -std::sin(a);
    r.m[8] = std::sin(a); r.m[10] = std::cos(a);
    return r;
}

static Mat4 rotX(float a)
{
    Mat4 r = ident();
    r.m[5] = std::cos(a); r.m[6] = std::sin(a);
    r.m[9] = -std::sin(a); r.m[10] = std::cos(a);
    return r;
}

static Mat4 translate(float x, float y, float z)
{
    Mat4 r = ident();
    r.m[12] = x; r.m[13] = y; r.m[14] = z;
    return r;
}

// Right-handed perspective, row-vector convention, D3D depth range 0..1.
static Mat4 perspective(float fovy, float aspect, float zn, float zf)
{
    float f = 1.0f / std::tan(fovy * 0.5f);
    Mat4 r = {};
    r.m[0] = f / aspect;
    r.m[5] = f;
    r.m[10] = zf / (zn - zf);
    r.m[11] = -1;
    r.m[14] = zn * zf / (zn - zf);
    return r;
}

struct Vtx { float p[3]; float c[3]; };

static void buildCube(Vtx *v)
{
    static const float faces[6][4][3] = {
        {{-1,-1, 1},{ 1,-1, 1},{ 1, 1, 1},{-1, 1, 1}},
        {{ 1,-1,-1},{-1,-1,-1},{-1, 1,-1},{ 1, 1,-1}},
        {{-1,-1,-1},{-1,-1, 1},{-1, 1, 1},{-1, 1,-1}},
        {{ 1,-1, 1},{ 1,-1,-1},{ 1, 1,-1},{ 1, 1, 1}},
        {{-1, 1, 1},{ 1, 1, 1},{ 1, 1,-1},{-1, 1,-1}},
        {{-1,-1,-1},{ 1,-1,-1},{ 1,-1, 1},{-1,-1, 1}},
    };
    static const float cols[6][3] = {{1,0,0},{0,1,0},{0,0,1},{1,1,0},{1,0,1},{0,1,1}};
    static const int idx[6] = {0, 1, 2, 0, 2, 3};
    int n = 0;
    for (int f = 0; f < 6; ++f)
        for (int i = 0; i < 6; ++i) {
            std::memcpy(v[n].p, faces[f][idx[i]], sizeof(v[n].p));
            std::memcpy(v[n].c, cols[f], sizeof(v[n].c));
            ++n;
        }
}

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

static void writeBmp(const char *path, const unsigned char *rgba, UINT pitch)
{
    FILE *f = std::fopen(path, "wb");
    if (!f) return;
    const UINT row = W * 3, size = row * H;
    unsigned char hdr[54] = {'B', 'M'};
    *(UINT *)(hdr + 2) = 54 + size;
    *(UINT *)(hdr + 10) = 54;
    *(UINT *)(hdr + 14) = 40;
    *(int *)(hdr + 18) = (int)W;
    *(int *)(hdr + 22) = -(int)H;
    *(unsigned short *)(hdr + 26) = 1;
    *(unsigned short *)(hdr + 28) = 24;
    *(UINT *)(hdr + 34) = size;
    std::fwrite(hdr, 1, 54, f);
    for (UINT y = 0; y < H; ++y)
        for (UINT x = 0; x < W; ++x) {
            const unsigned char *p = rgba + y * pitch + x * 4;
            unsigned char bgr[3] = {p[2], p[1], p[0]};
            std::fwrite(bgr, 1, 3, f);
        }
    std::fclose(f);
}

int main(int argc, char **argv)
{
    if (argc < 3) { std::printf("usage: %s hw|warp out.bmp [variant] [frames]\n", argv[0]); return 2; }
    const bool warp = !std::strcmp(argv[1], "warp");
    const unsigned variant = argc > 3 ? (unsigned)std::strtoul(argv[3], nullptr, 0) : 0;
    const int frames = argc > 4 ? std::atoi(argv[4]) : 1;
    IDXGIAdapter *adapter = warp ? nullptr : findAdapter(L"Allwinner");
    if (!warp && !adapter) { std::printf("FAIL no Allwinner adapter\n"); return 1; }
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
    ID3D11Device *dev = nullptr;
    ID3D11DeviceContext *ctx = nullptr;
    D3D_FEATURE_LEVEL got;
    CHECK(D3D11CreateDevice(adapter, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
                            levels, 3, D3D11_SDK_VERSION, &dev, &got, &ctx));
    std::printf("feature level 0x%x\n", (unsigned)got);

    const DXGI_FORMAT depthFormat = (variant & 2) ? DXGI_FORMAT_D32_FLOAT :
                                    (variant & 8) ? DXGI_FORMAT_D16_UNORM : DXGI_FORMAT_D24_UNORM_S8_UINT;
    UINT support = 0;
    dev->CheckFormatSupport(depthFormat, &support);
    std::printf("depth format %u support 0x%08x\n", (unsigned)depthFormat, support);

    const char source[] =
        "cbuffer CB : register(b0) { row_major float4x4 mvp; };\n"
        "struct VSIn { float3 pos : POSITION; float3 col : COLOR; };\n"
        "struct VSOut { float4 pos : SV_POSITION; float3 col : COLOR; };\n"
        "VSOut VSMain(VSIn i) { VSOut o; o.pos = mul(float4(i.pos,1.0), mvp); o.col = i.col; return o; }\n"
        "float4 PSMain(VSOut i) : SV_TARGET { return float4(i.col, 1.0); }\n";
    ID3DBlob *vsCode = nullptr, *psCode = nullptr;
    CHECK(D3DCompile(source, sizeof(source) - 1, nullptr, nullptr, nullptr, "VSMain", "vs_4_0", 0, 0, &vsCode, nullptr));
    CHECK(D3DCompile(source, sizeof(source) - 1, nullptr, nullptr, nullptr, "PSMain", "ps_4_0", 0, 0, &psCode, nullptr));
    ID3D11VertexShader *vs = nullptr;
    ID3D11PixelShader *ps = nullptr;
    CHECK(dev->CreateVertexShader(vsCode->GetBufferPointer(), vsCode->GetBufferSize(), nullptr, &vs));
    CHECK(dev->CreatePixelShader(psCode->GetBufferPointer(), psCode->GetBufferSize(), nullptr, &ps));
    const D3D11_INPUT_ELEMENT_DESC il[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"COLOR", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0},
    };
    ID3D11InputLayout *layout = nullptr;
    CHECK(dev->CreateInputLayout(il, 2, vsCode->GetBufferPointer(), vsCode->GetBufferSize(), &layout));

    Vtx verts[36];
    buildCube(verts);
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = sizeof(verts);
    bd.Usage = D3D11_USAGE_IMMUTABLE;
    bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    D3D11_SUBRESOURCE_DATA sr = {verts, 0, 0};
    ID3D11Buffer *vbo = nullptr;
    CHECK(dev->CreateBuffer(&bd, &sr, &vbo));

    D3D11_BUFFER_DESC cbd = {};
    cbd.ByteWidth = sizeof(Mat4);
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (variant & 4) {
        cbd.Usage = D3D11_USAGE_DEFAULT;
    } else {
        cbd.Usage = D3D11_USAGE_DYNAMIC;
        cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    }
    ID3D11Buffer *cbo = nullptr;
    CHECK(dev->CreateBuffer(&cbd, nullptr, &cbo));

    D3D11_TEXTURE2D_DESC td = {};
    td.Width = W;
    td.Height = H;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    ID3D11Texture2D *rt = nullptr;
    CHECK(dev->CreateTexture2D(&td, nullptr, &rt));
    ID3D11RenderTargetView *rtv = nullptr;
    CHECK(dev->CreateRenderTargetView(rt, nullptr, &rtv));

    ID3D11DepthStencilView *dsv = nullptr;
    if (!(variant & 1)) {
        D3D11_TEXTURE2D_DESC dd = td;
        dd.Format = depthFormat;
        dd.BindFlags = D3D11_BIND_DEPTH_STENCIL;
        ID3D11Texture2D *depth = nullptr;
        CHECK(dev->CreateTexture2D(&dd, nullptr, &depth));
        CHECK(dev->CreateDepthStencilView(depth, nullptr, &dsv));
    }
    D3D11_DEPTH_STENCIL_DESC dsd = {};
    dsd.DepthEnable = TRUE;
    dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    dsd.DepthFunc = D3D11_COMPARISON_LESS;
    ID3D11DepthStencilState *dss = nullptr;
    CHECK(dev->CreateDepthStencilState(&dsd, &dss));
    D3D11_RASTERIZER_DESC rsd = {};
    rsd.FillMode = D3D11_FILL_SOLID;
    rsd.CullMode = D3D11_CULL_NONE;
    rsd.DepthClipEnable = TRUE;
    ID3D11RasterizerState *rs = nullptr;
    CHECK(dev->CreateRasterizerState(&rsd, &rs));

    ctx->OMSetDepthStencilState(dss, 1);
    ctx->OMSetRenderTargets(1, &rtv, dsv);
    ctx->RSSetState(rs);
    D3D11_VIEWPORT vp = {0, 0, (float)W, (float)H, 0, 1};
    ctx->RSSetViewports(1, &vp);

    const float clear[4] = {0.05f, 0.05f, 0.08f, 1.0f};
    for (int frame = 0; frame < frames; ++frame) {
        const float a = 0.6f * (float)(frame + 1) * 0.25f;
        Mat4 model = mul(rotY(a), rotX(0.5f));
        Mat4 mvp = mul(mul(model, translate(0, 0, -6.5f)), perspective(0.6f, (float)W / H, 0.1f, 100.0f));
        if (variant & 4) {
            ctx->UpdateSubresource(cbo, 0, nullptr, mvp.m, 0, 0);
        } else {
            D3D11_MAPPED_SUBRESOURCE map;
            CHECK(ctx->Map(cbo, 0, D3D11_MAP_WRITE_DISCARD, 0, &map));
            std::memcpy(map.pData, mvp.m, sizeof(mvp.m));
            ctx->Unmap(cbo, 0);
        }
        ctx->ClearRenderTargetView(rtv, clear);
        if (dsv) ctx->ClearDepthStencilView(dsv, D3D11_CLEAR_DEPTH, 1.0f, 0);
        const UINT stride = sizeof(Vtx), offset = 0;
        ctx->IASetInputLayout(layout);
        ctx->IASetVertexBuffers(0, 1, &vbo, &stride, &offset);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(vs, nullptr, 0);
        ctx->VSSetConstantBuffers(0, 1, &cbo);
        ctx->PSSetShader(ps, nullptr, 0);
        ctx->Draw(36, 0);
        ctx->Flush();
    }

    D3D11_TEXTURE2D_DESC sd = td;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D *staging = nullptr;
    CHECK(dev->CreateTexture2D(&sd, nullptr, &staging));
    ctx->CopyResource(staging, rt);
    D3D11_MAPPED_SUBRESOURCE map;
    CHECK(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &map));
    const unsigned char *px = (const unsigned char *)map.pData;
    unsigned drawn = 0;
    for (UINT y = 0; y < H; ++y)
        for (UINT x = 0; x < W; ++x) {
            const unsigned char *p = px + y * map.RowPitch + x * 4;
            if (p[0] > 30 || p[1] > 30 || p[2] > 40) ++drawn;
        }
    const unsigned char *c = px + (H / 2) * map.RowPitch + (W / 2) * 4;
    std::printf("variant %u: %u drawn pixels, centre %02x%02x%02x%02x\n", variant, drawn, c[0], c[1], c[2], c[3]);
    writeBmp(argv[2], px, map.RowPitch);
    ctx->Unmap(staging, 0);
    return 0;
}
