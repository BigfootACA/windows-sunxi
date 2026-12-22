/* SPDX-License-Identifier: GPL-2.0-or-later */
// Headless D3D11 check of D2D's bitmap upload path on the sunxi GPU or WARP:
// Map(WRITE) a STAGING B8G8R8A8 texture, fill it through RowPitch, Unmap,
// CopySubresourceRegion it into a DEFAULT texture at (dx, dy), read back.
// Task Manager's 258x258 upload arrived as random noise.
//
// usage: g1-d3d-stagingcopy.exe hw|warp [reuse]
//   reuse: 1 = Map/copy the same staging texture twice with different data
#include <windows.h>
#include <d3d11.h>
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

static unsigned char pat(UINT x, UINT y, UINT c, UINT seed)
{
    return (unsigned char)((x * 7 + y * 13 + c * 61 + seed * 31) & 0xff);
}

int main(int argc, char **argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    const bool warp = argc > 1 && !std::strcmp(argv[1], "warp");
    const bool reuse = argc > 2 && std::atoi(argv[2]) != 0;
    IDXGIAdapter *adapter = warp ? nullptr : findAdapter(L"Allwinner");
    if (!warp && !adapter) { std::printf("FAIL no Allwinner adapter\n"); return 1; }
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
    ID3D11Device *dev = nullptr;
    ID3D11DeviceContext *ctx = nullptr;
    HRESULT hr = D3D11CreateDevice(adapter, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
                                   levels, 2, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    if (FAILED(hr)) { std::printf("FAIL device 0x%08lx\n", (unsigned long)hr); return 1; }

    const UINT AW = 1024, AH = 832;   /* the atlas */
    D3D11_TEXTURE2D_DESC ad = {};
    ad.Width = AW; ad.Height = AH; ad.MipLevels = 1; ad.ArraySize = 1;
    ad.Format = DXGI_FORMAT_B8G8R8A8_UNORM; ad.SampleDesc.Count = 1;
    ad.Usage = D3D11_USAGE_DEFAULT; ad.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    ID3D11Texture2D *atlas = nullptr;
    dev->CreateTexture2D(&ad, nullptr, &atlas);
    ID3D11RenderTargetView *rtv = nullptr;
    dev->CreateRenderTargetView(atlas, nullptr, &rtv);
    const float zero[4] = {0, 0, 0, 0};
    ctx->ClearRenderTargetView(rtv, zero);
    ad.Usage = D3D11_USAGE_STAGING; ad.BindFlags = 0; ad.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D *readback = nullptr;
    dev->CreateTexture2D(&ad, nullptr, &readback);

    const UINT sizes[][2] = {{12, 12}, {13, 13}, {64, 64}, {256, 256}, {258, 258}, {300, 200}, {512, 300}};
    int failures = 0;

    /* 1) A new STAGING texture (no initial data): how much of it is not zero?
     * 2) Map(WRITE) writing only every 8th row: the other rows must keep what
     *    was there (zero, or the first pass's pattern). */
    for (auto &s : sizes) {
        const UINT w = s[0], h = s[1];
        D3D11_TEXTURE2D_DESC sd = {};
        sd.Width = w; sd.Height = h; sd.MipLevels = 1; sd.ArraySize = 1;
        sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM; sd.SampleDesc.Count = 1;
        sd.Usage = D3D11_USAGE_STAGING; sd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE | D3D11_CPU_ACCESS_READ;
        ID3D11Texture2D *st = nullptr;
        if (FAILED(dev->CreateTexture2D(&sd, nullptr, &st))) continue;
        D3D11_MAPPED_SUBRESOURCE m;
        unsigned nonzero = 0;
        if (SUCCEEDED(ctx->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
            for (UINT y = 0; y < h; ++y)
                for (UINT x = 0; x < w * 4; ++x)
                    nonzero += ((const unsigned char *)m.pData)[y * m.RowPitch + x] != 0;
            ctx->Unmap(st, 0);
        }
        /* full pattern, then a sparse WRITE map that changes only rows % 8 == 0 */
        if (SUCCEEDED(ctx->Map(st, 0, D3D11_MAP_WRITE, 0, &m))) {
            for (UINT y = 0; y < h; ++y)
                for (UINT x = 0; x < w * 4; ++x)
                    ((unsigned char *)m.pData)[y * m.RowPitch + x] = pat(x / 4, y, x % 4, 1);
            ctx->Unmap(st, 0);
        }
        if (SUCCEEDED(ctx->Map(st, 0, D3D11_MAP_WRITE, 0, &m))) {
            for (UINT y = 0; y < h; y += 8)
                for (UINT x = 0; x < w * 4; ++x)
                    ((unsigned char *)m.pData)[y * m.RowPitch + x] = pat(x / 4, y, x % 4, 2);
            ctx->Unmap(st, 0);
        }
        unsigned lost = 0;
        if (SUCCEEDED(ctx->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
            for (UINT y = 0; y < h; ++y)
                for (UINT x = 0; x < w * 4; ++x)
                    lost += ((const unsigned char *)m.pData)[y * m.RowPitch + x] != pat(x / 4, y, x % 4, y % 8 ? 1 : 2);
            ctx->Unmap(st, 0);
        }
        std::printf("%s %ux%u new-staging nonzero=%u/%u, partial WRITE lost=%u\n",
                    warp ? "warp" : "hw", w, h, nonzero, w * h * 4, lost);
        failures += nonzero != 0 || lost != 0;
        st->Release();
    }
    for (auto &s : sizes) {
        const UINT w = s[0], h = s[1];
        D3D11_TEXTURE2D_DESC sd = {};
        sd.Width = w; sd.Height = h; sd.MipLevels = 1; sd.ArraySize = 1;
        sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM; sd.SampleDesc.Count = 1;
        sd.Usage = D3D11_USAGE_STAGING; sd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        ID3D11Texture2D *st = nullptr;
        hr = dev->CreateTexture2D(&sd, nullptr, &st);
        if (FAILED(hr)) { std::printf("%ux%u CreateTexture2D 0x%08lx\n", w, h, (unsigned long)hr); ++failures; continue; }
        const UINT passes = reuse ? 2 : 1;
        UINT pitch = 0;
        for (UINT p = 0; p < passes; ++p) {
            D3D11_MAPPED_SUBRESOURCE m;
            hr = ctx->Map(st, 0, D3D11_MAP_WRITE, 0, &m);
            if (FAILED(hr) || !m.pData) { std::printf("%ux%u Map WRITE 0x%08lx\n", w, h, (unsigned long)hr); ++failures; break; }
            pitch = m.RowPitch;
            for (UINT y = 0; y < h; ++y)
                for (UINT x = 0; x < w; ++x)
                    for (UINT c = 0; c < 4; ++c)
                        ((unsigned char *)m.pData)[y * m.RowPitch + x * 4 + c] = pat(x, y, c, w + p);
            ctx->Unmap(st, 0);
            D3D11_BOX box = {0, 0, 0, w, h, 1};
            ctx->CopySubresourceRegion(atlas, 0, 0, 1, 0, st, 0, &box);
        }
        ctx->CopyResource(readback, atlas);
        D3D11_MAPPED_SUBRESOURCE m;
        hr = ctx->Map(readback, 0, D3D11_MAP_READ, 0, &m);
        if (FAILED(hr) || !m.pData) { std::printf("%ux%u Map READ 0x%08lx\n", w, h, (unsigned long)hr); ++failures; st->Release(); continue; }
        unsigned bad = 0, fx = 0, fy = 0;
        for (UINT y = 0; y < h; ++y)
            for (UINT x = 0; x < w; ++x)
                for (UINT c = 0; c < 4; ++c)
                    if (((const unsigned char *)m.pData)[(y + 1) * m.RowPitch + x * 4 + c] != pat(x, y, c, w + passes - 1)) {
                        if (!bad) { fx = x; fy = y; }
                        ++bad;
                    }
        ctx->Unmap(readback, 0);
        std::printf("%s %ux%u pitch=%u reuse=%d: %u bad bytes (first %u,%u)\n",
                    warp ? "warp" : "hw", w, h, pitch, reuse ? 1 : 0, bad, fx, fy);
        failures += bad != 0;
        st->Release();
    }
    return failures ? 3 : 0;
}
