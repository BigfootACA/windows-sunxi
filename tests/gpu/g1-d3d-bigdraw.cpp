/* SPDX-License-Identifier: GPL-2.0-or-later */
// Headless D3D11 stress of one large non-indexed triangle-list draw, shaped
// like Direct2D's glyph geometry draws: 12-byte vertices (float2 position +
// R8G8B8A8_UNORM colour) written through a DYNAMIC buffer, Draw(count, start)
// with junk vertices before `start`. Writes the result as a BMP so hw and
// WARP runs can be diffed.
//
// usage: g1-d3d-bigdraw.exe hw|warp out.bmp [start] [tris] [dynamic(0/1)] [bufbytes]
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <d3dcompiler.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>

static const UINT W = 512, H = 256;

#define CHECK(expr) do { HRESULT hr_ = (expr); if (FAILED(hr_)) { \
    std::printf("FAIL %s = 0x%08lx (line %d)\n", #expr, (unsigned long)hr_, __LINE__); return 1; } } while (0)

struct Vtx { float x, y; UINT rgba; };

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

int main(int argc, char **argv)
{
    if (argc < 3) { std::printf("usage: %s hw|warp out.bmp [start] [tris] [dynamic] [bufbytes]\n", argv[0]); return 2; }
    const bool warp = !std::strcmp(argv[1], "warp");
    const UINT start = argc > 3 ? (UINT)std::atoi(argv[3]) : 502u;
    const UINT tris = argc > 4 ? (UINT)std::atoi(argv[4]) : 1200u;
    const bool dynamic = argc > 5 ? std::atoi(argv[5]) != 0 : true;
    UINT bufBytes = argc > 6 ? (UINT)std::atoi(argv[6]) : 240012u;
    const UINT count = tris * 3;
    if (bufBytes < (start + count) * sizeof(Vtx)) bufBytes = (start + count) * sizeof(Vtx);

    IDXGIAdapter *adapter = warp ? nullptr : findAdapter(L"Allwinner");
    if (!warp && !adapter) { std::printf("FAIL no Allwinner adapter\n"); return 1; }
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
    ID3D11Device *dev = nullptr;
    ID3D11DeviceContext *ctx = nullptr;
    CHECK(D3D11CreateDevice(adapter, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
                            levels, 2, D3D11_SDK_VERSION, &dev, nullptr, &ctx));

    const char source[] =
        "struct V { float4 p: SV_POSITION; float4 c: COLOR; };"
        "V vs(float2 p: POSITION, float4 c: COLOR) { V o; o.p = float4(p,0,1); o.c = c; return o; }"
        "float4 ps(V i): SV_TARGET { return i.c; }";
    ID3DBlob *vsCode = nullptr, *psCode = nullptr;
    CHECK(D3DCompile(source, sizeof(source) - 1, nullptr, nullptr, nullptr, "vs", "vs_4_0", 0, 0, &vsCode, nullptr));
    CHECK(D3DCompile(source, sizeof(source) - 1, nullptr, nullptr, nullptr, "ps", "ps_4_0", 0, 0, &psCode, nullptr));
    ID3D11VertexShader *vs = nullptr;
    ID3D11PixelShader *ps = nullptr;
    CHECK(dev->CreateVertexShader(vsCode->GetBufferPointer(), vsCode->GetBufferSize(), nullptr, &vs));
    CHECK(dev->CreatePixelShader(psCode->GetBufferPointer(), psCode->GetBufferSize(), nullptr, &ps));
    const D3D11_INPUT_ELEMENT_DESC attrs[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0},
    };
    ID3D11InputLayout *layout = nullptr;
    CHECK(dev->CreateInputLayout(attrs, 2, vsCode->GetBufferPointer(), vsCode->GetBufferSize(), &layout));

    // Vertices: `start` junk vertices (a huge red triangle fan that would
    // cover everything if fetched), then a grid of small triangles with a
    // colour gradient.
    Vtx *v = (Vtx *)std::calloc(bufBytes / sizeof(Vtx) + 1, sizeof(Vtx));
    for (UINT i = 0; i < start; ++i) { v[i].x = (i % 3 == 1) ? 3.0f : -1.0f; v[i].y = (i % 3 == 2) ? -3.0f : 1.0f; v[i].rgba = 0xff0000ffu; }
    const UINT cols = 60, rows = (tris / 2 + cols - 1) / cols;
    UINT t = 0;
    for (UINT r = 0; r < rows && t < tris; ++r)
        for (UINT c = 0; c < cols && t < tris; ++c) {
            const float x0 = -1.0f + 2.0f * c / cols, x1 = -1.0f + 2.0f * (c + 1) / cols;
            const float y0 = 1.0f - 2.0f * r / rows, y1 = 1.0f - 2.0f * (r + 1) / rows;
            const UINT col = 0xff000000u | (((r * 255) / rows) << 16) | (((c * 255) / cols) << 8) | 0x40u;
            const Vtx q[6] = {{x0, y0, col}, {x1, y0, col}, {x0, y1, col}, {x1, y0, col}, {x1, y1, col}, {x0, y1, col}};
            for (UINT k = 0; k < 6 && t < tris; k += 3, ++t)
                std::memcpy(&v[start + t * 3], &q[k], 3 * sizeof(Vtx));
        }

    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = bufBytes;
    bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    bd.Usage = dynamic ? D3D11_USAGE_DYNAMIC : D3D11_USAGE_DEFAULT;
    bd.CPUAccessFlags = dynamic ? D3D11_CPU_ACCESS_WRITE : 0;
    D3D11_SUBRESOURCE_DATA init{v, 0, 0};
    ID3D11Buffer *vbuf = nullptr;
    CHECK(dev->CreateBuffer(&bd, dynamic ? nullptr : &init, &vbuf));
    if (dynamic) {
        D3D11_MAPPED_SUBRESOURCE m{};
        CHECK(ctx->Map(vbuf, 0, D3D11_MAP_WRITE_DISCARD, 0, &m));
        std::memcpy(m.pData, v, bufBytes);
        ctx->Unmap(vbuf, 0);
    }

    D3D11_TEXTURE2D_DESC td{};
    td.Width = W; td.Height = H; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_RENDER_TARGET;
    ID3D11Texture2D *rt = nullptr;
    CHECK(dev->CreateTexture2D(&td, nullptr, &rt));
    ID3D11RenderTargetView *rtv = nullptr;
    CHECK(dev->CreateRenderTargetView(rt, nullptr, &rtv));
    td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D *staging = nullptr;
    CHECK(dev->CreateTexture2D(&td, nullptr, &staging));

    const float black[4] = {0, 0, 0, 1};
    ctx->ClearRenderTargetView(rtv, black);
    ctx->OMSetRenderTargets(1, &rtv, nullptr);
    D3D11_VIEWPORT vp{0, 0, (float)W, (float)H, 0, 1};
    ctx->RSSetViewports(1, &vp);
    UINT stride = sizeof(Vtx), offset = 0;
    ctx->IASetVertexBuffers(0, 1, &vbuf, &stride, &offset);
    ctx->IASetInputLayout(layout);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(vs, nullptr, 0);
    ctx->PSSetShader(ps, nullptr, 0);
    ctx->Draw(count, start);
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
    std::printf("%s start=%u tris=%u dynamic=%d buf=%u -> %s\n", warp ? "warp" : "hw", start, tris, dynamic ? 1 : 0,
                bufBytes, f ? argv[2] : "bmp FAILED");
    return 0;
}
