/* SPDX-License-Identifier: GPL-2.0-or-later */
// D3D11 -> GDI interop check (IDXGISurface1::GetDC), the path Direct2D's GDI
// interop and RichEdit-style text surfaces use: a GDI-compatible BGRA texture
// is cleared on the GPU, then GDI reads it through GetDC (GetPixel and a
// BitBlt into a DIB section). Both must see the GPU's colour.
//
// usage: g1-d3d-gdidc.exe hw|warp

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <cstdio>
#include <cwchar>
#include <cstring>

static IDXGIAdapter *findAdapter(const wchar_t *needle)
{
    IDXGIFactory1 *factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void **)&factory))) return nullptr;
    IDXGIAdapter1 *adapter = nullptr, *found = nullptr;
    for (UINT i = 0; factory->EnumAdapters1(i, &adapter) == S_OK; ++i) {
        DXGI_ADAPTER_DESC1 d;
        adapter->GetDesc1(&d);
        if (!found && wcsstr(d.Description, needle)) found = adapter;
        else adapter->Release();
    }
    factory->Release();
    return found;
}

int main(int argc, char **argv)
{
    const bool warp = argc > 1 && !std::strcmp(argv[1], "warp");
    IDXGIAdapter *adapter = warp ? nullptr : findAdapter(L"PowerVR");
    if (!warp && !adapter) { std::printf("FAIL no PowerVR adapter\n"); return 1; }

    ID3D11Device *dev = nullptr;
    ID3D11DeviceContext *ctx = nullptr;
    const D3D_FEATURE_LEVEL fl[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
    HRESULT hr = D3D11CreateDevice(adapter, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                   D3D11_CREATE_DEVICE_BGRA_SUPPORT, fl, 3, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    if (FAILED(hr)) { std::printf("FAIL D3D11CreateDevice 0x%08lx\n", hr); return 1; }

    if (argc > 2) Sleep(1500);   /* "wait": lets the UMD see C:\ProgramData\sunxi\drawlog (checked once a second) */
    const UINT W = 256, H = 128;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = W; td.Height = H; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    td.MiscFlags = D3D11_RESOURCE_MISC_GDI_COMPATIBLE;
    ID3D11Texture2D *tex = nullptr;
    hr = dev->CreateTexture2D(&td, nullptr, &tex);
    if (FAILED(hr)) { std::printf("FAIL CreateTexture2D(GDI_COMPATIBLE) 0x%08lx\n", hr); return 1; }
    ID3D11RenderTargetView *rtv = nullptr;
    dev->CreateRenderTargetView(tex, nullptr, &rtv);

    int bad = 0;
    for (int round = 0; round < 3; ++round) {
        const float colours[3][4] = {{1, 0, 0, 1}, {0, 1, 0, 1}, {0, 0, 1, 1}};
        const COLORREF want[3] = {RGB(255, 0, 0), RGB(0, 255, 0), RGB(0, 0, 255)};
        ctx->ClearRenderTargetView(rtv, colours[round]);
        ctx->OMSetRenderTargets(0, nullptr, nullptr);

        IDXGISurface1 *surf = nullptr;
        tex->QueryInterface(__uuidof(IDXGISurface1), (void **)&surf);
        HDC hdc = nullptr;
        hr = surf->GetDC(FALSE, &hdc);
        if (FAILED(hr)) { std::printf("FAIL GetDC 0x%08lx\n", hr); return 1; }

        const COLORREF px = GetPixel(hdc, W / 2, H / 2);

        BITMAPINFO bi = {};
        bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
        bi.bmiHeader.biWidth = W; bi.bmiHeader.biHeight = -(LONG)H;
        bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
        void *bits = nullptr;
        HDC mem = CreateCompatibleDC(nullptr);
        HBITMAP dib = CreateDIBSection(mem, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        HGDIOBJ old = SelectObject(mem, dib);
        BitBlt(mem, 0, 0, W, H, hdc, 0, 0, SRCCOPY);
        GdiFlush();
        const DWORD blt = ((const DWORD *)bits)[(H / 2) * W + W / 2] & 0xFFFFFFu;
        const DWORD wantBgr = (GetRValue(want[round]) << 16) | (GetGValue(want[round]) << 8) | GetBValue(want[round]);

        /* The same BitBlt into a device bitmap (compatible with the screen):
         * with GDI hardware acceleration that is a GDI surface of the display
         * driver, so the copy runs as a DxgkDdiRenderKm BitBlt whose source is
         * the D3D allocation (what a window DC destination does). */
        HDC screen = GetDC(nullptr);
        HDC dmem = CreateCompatibleDC(screen);
        HBITMAP dbm = CreateCompatibleBitmap(screen, W, H);
        HGDIOBJ dold = SelectObject(dmem, dbm);
        PatBlt(dmem, 0, 0, W, H, WHITENESS);
        BitBlt(dmem, 0, 0, W, H, hdc, 0, 0, SRCCOPY);
        GdiFlush();
        const COLORREF dev = GetPixel(dmem, W / 2, H / 2) & 0xFFFFFFu;
        SelectObject(dmem, dold);
        DeleteObject(dbm);
        DeleteDC(dmem);
        ReleaseDC(nullptr, screen);

        RECT r = {};
        surf->ReleaseDC(&r);
        surf->Release();

        const bool ok = (px & 0xFFFFFFu) == want[round] && blt == wantBgr && dev == want[round];
        if (!ok) ++bad;
        std::printf("%s round %d: GetPixel 0x%06lx (want 0x%06lx), BitBlt 0x%06lx (want 0x%06lx), "
                    "device bitmap 0x%06lx %s\n",
                    warp ? "warp" : "hw", round, px & 0xFFFFFFu, want[round], blt, wantBgr, dev, ok ? "ok" : "WRONG");
        SelectObject(mem, old);
        DeleteObject(dib);
        DeleteDC(mem);
    }
    std::printf("%s: %d/3 rounds wrong\n", warp ? "warp" : "hw", bad);
    return bad ? 2 : 0;
}
