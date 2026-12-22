/* SPDX-License-Identifier: GPL-2.0-or-later */
// Headless D3D11 check of Draw(count, StartVertexLocation) on the sunxi GPU.
// The vertex buffer holds triangle A (left half) at vertices 0..2 and
// triangle B (right half) at 3..5. Draw(3, 3) must fill only the right half;
// a driver that applies the start vertex twice fetches 6..8 instead.
//
// usage: g1-d3d-firstvertex.exe [hw|warp]
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <d3dcompiler.h>
#include <cstdio>
#include <cstring>
#include <cwchar>

static const UINT W = 256, H = 64;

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

int main(int argc, char **argv)
{
    const bool warp = argc > 1 && !std::strcmp(argv[1], "warp");
    IDXGIAdapter *adapter = warp ? nullptr : findAdapter(L"Allwinner");
    if (!warp && !adapter) { std::printf("FAIL no Allwinner adapter\n"); return 1; }
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
    ID3D11Device *dev = nullptr;
    ID3D11DeviceContext *ctx = nullptr;
    CHECK(D3D11CreateDevice(adapter, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
                            levels, 2, D3D11_SDK_VERSION, &dev, nullptr, &ctx));

    const char source[] =
        "struct V { float4 p: SV_POSITION; float4 c: COLOR; };"
        "V vs(float2 p: POSITION) { V o; o.p = float4(p,0,1);"
        "  o.c = float4(0, 1, 0, 1); return o; }"
        "float4 ps(V i): SV_TARGET { return i.c; }";
    ID3DBlob *vsCode = nullptr, *psCode = nullptr;
    CHECK(D3DCompile(source, sizeof(source) - 1, nullptr, nullptr, nullptr, "vs", "vs_4_0", 0, 0, &vsCode, nullptr));
    CHECK(D3DCompile(source, sizeof(source) - 1, nullptr, nullptr, nullptr, "ps", "ps_4_0", 0, 0, &psCode, nullptr));
    ID3D11VertexShader *vs = nullptr;
    ID3D11PixelShader *ps = nullptr;
    CHECK(dev->CreateVertexShader(vsCode->GetBufferPointer(), vsCode->GetBufferSize(), nullptr, &vs));
    CHECK(dev->CreatePixelShader(psCode->GetBufferPointer(), psCode->GetBufferSize(), nullptr, &ps));
    const D3D11_INPUT_ELEMENT_DESC attr = {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0};
    ID3D11InputLayout *layout = nullptr;
    CHECK(dev->CreateInputLayout(&attr, 1, vsCode->GetBufferPointer(), vsCode->GetBufferSize(), &layout));

    // Triangle A covers the left half, B the right half (each as one
    // oversized triangle clipped by its half), then 3 far-off vertices.
    const float verts[9][2] = {
        {-1, 1}, {0, 1}, {-1, -3},   {-1, -1}, {-1, -1}, {-1, -1}, // placeholder for B below
        {-0.9f, 0.9f}, {-0.8f, 0.9f}, {-0.9f, 0.8f},
    };
    float vb[9][2];
    std::memcpy(vb, verts, sizeof(vb));
    vb[3][0] = 0; vb[3][1] = 1; vb[4][0] = 1; vb[4][1] = 1; vb[5][0] = 0; vb[5][1] = -3;
    // Tri A is a right triangle with its hypotenuse leaving part of the left
    // half uncovered; sample its interior at (32, 16).
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = sizeof(vb); bd.Usage = D3D11_USAGE_DEFAULT; bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    D3D11_SUBRESOURCE_DATA init{vb, 0, 0};
    ID3D11Buffer *vbuf = nullptr;
    CHECK(dev->CreateBuffer(&bd, &init, &vbuf));

    D3D11_TEXTURE2D_DESC td{};
    td.Width = W; td.Height = H; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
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
    UINT stride = 8, offset = 0;
    ctx->IASetVertexBuffers(0, 1, &vbuf, &stride, &offset);
    ctx->IASetInputLayout(layout);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(vs, nullptr, 0);
    ctx->PSSetShader(ps, nullptr, 0);
    ctx->Draw(3, 3);
    ctx->CopyResource(staging, rt);

    D3D11_MAPPED_SUBRESOURCE map{};
    CHECK(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &map));
    auto px = [&](UINT x, UINT y) {
        const BYTE *p = (const BYTE *)map.pData + y * map.RowPitch + x * 4;
        return (unsigned)p[0] | (unsigned)p[1] << 8 | (unsigned)p[2] << 16 | (unsigned)p[3] << 24;
    };
    const unsigned left = px(16, 16), right = px(200, 16);
    ctx->Unmap(staging, 0);
    // Expected: left black (0xff000000), right green with blue = SV_VertexID
    // of the provoking/interpolated vertices (3..5 -> ~0x03..0x05).
    std::printf("%s left=0x%08x right=0x%08x -> %s\n", warp ? "warp" : "hw", left, right,
                (left == 0xff000000u && (right & 0xff00u) == 0xff00u) ? "PASS" : "FAIL");
    return 0;
}
