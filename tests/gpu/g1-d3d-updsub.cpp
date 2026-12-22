/* SPDX-License-Identifier: GPL-2.0-or-later */
// Headless D3D11 check of UpdateSubresource with a destination box on the
// sunxi GPU, in the pattern DWM uses every frame (an 806-texel-wide texture
// updated at x=789 w=17 and at x=0 w=646, between draws that sample it).
// Prints mismatching texels against the expected contents.
//
// usage: g1-d3d-updsub.exe hw|warp [fmt] [height] [rounds]
//   fmt: b = B8G8R8A8_UNORM (default), a = A8_UNORM, r = R8G8B8A8_UNORM
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <vector>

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
    const char fmtc = argc > 2 ? argv[2][0] : 'b';
    const UINT H = argc > 3 ? (UINT)std::atoi(argv[3]) : 4u;
    const int rounds = argc > 4 ? std::atoi(argv[4]) : 3;
    const UINT W = 806;
    const DXGI_FORMAT fmt = fmtc == 'a' ? DXGI_FORMAT_A8_UNORM :
                            fmtc == 'r' ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM;
    const UINT bpp = fmtc == 'a' ? 1u : 4u;

    IDXGIAdapter *adapter = warp ? nullptr : findAdapter(L"Allwinner");
    if (!warp && !adapter) { std::printf("FAIL no Allwinner adapter\n"); return 1; }
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
    ID3D11Device *dev = nullptr;
    ID3D11DeviceContext *ctx = nullptr;
    CHECK(D3D11CreateDevice(adapter, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
                            levels, 2, D3D11_SDK_VERSION, &dev, nullptr, &ctx));

    D3D11_TEXTURE2D_DESC td = {};
    td.Width = W; td.Height = H; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = fmt; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    std::vector<unsigned char> expect(W * H * bpp, 0);
    D3D11_SUBRESOURCE_DATA init = {expect.data(), W * bpp, 0};
    ID3D11Texture2D *tex = nullptr;
    CHECK(dev->CreateTexture2D(&td, &init, &tex));
    ID3D11ShaderResourceView *srv = nullptr;
    CHECK(dev->CreateShaderResourceView(tex, nullptr, &srv));
    /* A render target the "draws" go to, so the texture is in GPU use between updates. */
    D3D11_TEXTURE2D_DESC rd = {};
    rd.Width = 64; rd.Height = 64; rd.MipLevels = 1; rd.ArraySize = 1;
    rd.Format = DXGI_FORMAT_B8G8R8A8_UNORM; rd.SampleDesc.Count = 1;
    rd.Usage = D3D11_USAGE_DEFAULT; rd.BindFlags = D3D11_BIND_RENDER_TARGET;
    ID3D11Texture2D *rt = nullptr;
    CHECK(dev->CreateTexture2D(&rd, nullptr, &rt));
    ID3D11RenderTargetView *rtv = nullptr;
    CHECK(dev->CreateRenderTargetView(rt, nullptr, &rtv));

    unsigned seed = 1;
    for (int r = 0; r < rounds; ++r) {
        const UINT boxes[2][2] = {{789, 17}, {0, 646}};
        for (int b = 0; b < 2; ++b) {
            const UINT x = boxes[b][0], w = boxes[b][1];
            std::vector<unsigned char> src(w * H * bpp);
            for (auto &c : src) c = (unsigned char)((seed = seed * 1103515245u + 12345u) >> 16);
            D3D11_BOX box = {x, 0, 0, x + w, H, 1};
            ctx->UpdateSubresource(tex, 0, &box, src.data(), w * bpp, 0);
            for (UINT y = 0; y < H; ++y)
                std::memcpy(&expect[(y * W + x) * bpp], &src[y * w * bpp], w * bpp);
            /* keep the texture busy: bind it and clear a target, as a draw would */
            ctx->PSSetShaderResources(0, 1, &srv);
            const float c[4] = {0.1f, 0.2f, 0.3f, 1.0f};
            ctx->ClearRenderTargetView(rtv, c);
            ctx->Flush();
        }
    }

    td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D *staging = nullptr;
    CHECK(dev->CreateTexture2D(&td, nullptr, &staging));
    ctx->CopyResource(staging, tex);
    D3D11_MAPPED_SUBRESOURCE map;
    CHECK(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &map));
    unsigned bad = 0, firstX = 0, firstY = 0, lastX = 0;
    for (UINT y = 0; y < H; ++y)
        for (UINT x = 0; x < W; ++x)
            if (std::memcmp((const unsigned char *)map.pData + y * map.RowPitch + x * bpp,
                            &expect[(y * W + x) * bpp], bpp)) {
                if (!bad) { firstX = x; firstY = y; }
                lastX = x;
                ++bad;
            }
    ctx->Unmap(staging, 0);
    std::printf("%s fmt=%c %ux%u rounds=%d: %u bad texels (first %u,%u last x %u)\n",
                warp ? "warp" : "hw", fmtc, W, H, rounds, bad, firstX, firstY, lastX);
    return bad ? 3 : 0;
}
