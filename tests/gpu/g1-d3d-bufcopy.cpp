/* SPDX-License-Identifier: GPL-2.0-or-later */
// Headless D3D11 reproduction of D2D's glyph cache uploads on the sunxi GPU
// or WARP: a 512 KiB DYNAMIC vertex/SRV buffer is mapped (first DISCARD, then
// NO_OVERWRITE), glyph bytes are written at increasing offsets and each new
// range is copied with CopySubresourceRegion into a DEFAULT buffer at the
// same offset ([0,210), [210,11572), [11572,12872) as in Task Manager). The
// destination is read back through a staging buffer and compared byte by byte.
// On the A7Z the glyphs from the first ~4.5 KB of the second range rendered
// as nothing while later ones rendered.
//
// usage: g1-d3d-bufcopy.exe hw|warp [interleave]
//   interleave: draw-free variant that maps/copies again between ranges
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <cstdio>
#include <cstring>
#include <cwchar>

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

static unsigned char pattern(unsigned i) { return (unsigned char)((i * 7u + 3u) ^ (i >> 8)) | 1u; }

int main(int argc, char **argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    const bool warp = argc > 1 && !std::strcmp(argv[1], "warp");
    IDXGIAdapter *adapter = warp ? nullptr : findAdapter(L"Allwinner");
    if (!warp && !adapter) { std::printf("FAIL no Allwinner adapter\n"); return 1; }
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
    ID3D11Device *dev = nullptr;
    ID3D11DeviceContext *ctx = nullptr;
    HRESULT hr = D3D11CreateDevice(adapter, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
                                   levels, 2, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    if (FAILED(hr)) { std::printf("FAIL device 0x%08lx\n", (unsigned long)hr); return 1; }

    const UINT SIZE = 524288;
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = SIZE;
    bd.Usage = D3D11_USAGE_DYNAMIC;
    // dynamic source: NO_OVERWRITE on a dynamic SRV buffer needs
    // MapNoOverwriteOnDynamicBufferSRV (0 on the A7Z), so bind it as a VB
    bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    ID3D11Buffer *src = nullptr, *dst = nullptr, *staging = nullptr;
    if (FAILED(dev->CreateBuffer(&bd, nullptr, &src))) { std::printf("FAIL src\n"); return 1; }
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    bd.CPUAccessFlags = 0;
    if (FAILED(dev->CreateBuffer(&bd, nullptr, &dst))) { std::printf("FAIL dst\n"); return 1; }
    bd.Usage = D3D11_USAGE_STAGING;
    bd.BindFlags = 0;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(dev->CreateBuffer(&bd, nullptr, &staging))) { std::printf("FAIL staging\n"); return 1; }
    // a typed SRV on dst, as D2D has (R8_UINT)
    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = DXGI_FORMAT_R8_UINT;
    sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    sd.Buffer.FirstElement = 0;
    sd.Buffer.NumElements = SIZE;
    ID3D11ShaderResourceView *srv = nullptr;
    dev->CreateShaderResourceView(dst, &sd, &srv);

    // modes: (default) D2D order; onecopy = same maps, one copy of everything
    // at the end; aligned = 256-byte aligned cut points
    const char *mode = argc > 2 ? argv[2] : "";
    const bool onecopy = !std::strcmp(mode, "onecopy");
    UINT cuts[] = {0, 210, 11572, 12872};
    if (!std::strcmp(mode, "aligned")) { cuts[1] = 256; cuts[2] = 11520; }
    for (UINT r = 0; r + 1 < sizeof(cuts) / sizeof(cuts[0]); ++r) {
        D3D11_MAPPED_SUBRESOURCE m;
        hr = ctx->Map(src, 0, r == 0 ? D3D11_MAP_WRITE_DISCARD : D3D11_MAP_WRITE_NO_OVERWRITE, 0, &m);
        if (FAILED(hr)) { std::printf("FAIL map %u 0x%08lx\n", r, (unsigned long)hr); return 1; }
        for (UINT i = cuts[r]; i < cuts[r + 1]; ++i)
            ((unsigned char *)m.pData)[i] = pattern(i);
        ctx->Unmap(src, 0);
        if (!onecopy) {
            D3D11_BOX box = {cuts[r], 0, 0, cuts[r + 1], 1, 1};
            ctx->CopySubresourceRegion(dst, 0, cuts[r], 0, 0, src, 0, &box);
        }
    }
    if (onecopy) {
        D3D11_BOX box = {0, 0, 0, cuts[3], 1, 1};
        ctx->CopySubresourceRegion(dst, 0, 0, 0, 0, src, 0, &box);
    }
    ctx->CopyResource(staging, dst);
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m))) { std::printf("FAIL map staging\n"); return 1; }
    const unsigned char *p = (const unsigned char *)m.pData;
    UINT bad = 0, firstBad = ~0u, lastBad = 0, zero = 0;
    for (UINT i = 0; i < cuts[3]; ++i)
        if (p[i] != pattern(i)) {
            ++bad;
            if (!p[i]) ++zero;
            if (firstBad == ~0u) firstBad = i;
            lastBad = i;
        }
    ctx->Unmap(staging, 0);
    std::printf("%s: %u/%u bytes wrong (%u zero)", warp ? "warp" : "hw", bad, cuts[3], zero);
    if (bad) std::printf(" first=%u last=%u", firstBad, lastBad);
    std::printf("\n");
    return 0;
}
