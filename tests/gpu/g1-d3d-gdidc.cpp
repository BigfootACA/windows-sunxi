/* SPDX-License-Identifier: GPL-2.0-or-later */
// D3D11 -> GDI interop check (IDXGISurface1::GetDC), the path Direct2D's GDI
// interop and RichEdit-style text surfaces use: a GDI-compatible BGRA texture
// is cleared on the GPU, then GDI reads it through GetDC (GetPixel and a
// BitBlt into a DIB section). Both must see the GPU's colour.
// Then the other way round: what GDI draws there (also into the back buffer of
// a GDI-compatible swap chain), D3D must find when it goes on with the surface.
//
// usage: g1-d3d-gdidc.exe hw|warp

#include <windows.h>
#include <d3d11_1.h>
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

/* What GDI left in tex, read by D3D. */
static bool readBack(ID3D11Device *dev, ID3D11DeviceContext *ctx, ID3D11Texture2D *tex, DWORD *left, DWORD *right)
{
    D3D11_TEXTURE2D_DESC sd;
    tex->GetDesc(&sd);
    const UINT w = sd.Width, h = sd.Height;
    sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.MiscFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D *stage = nullptr;
    D3D11_MAPPED_SUBRESOURCE map = {};
    bool ok = false;
    if (FAILED(dev->CreateTexture2D(&sd, nullptr, &stage))) return false;
    ctx->CopyResource(stage, tex);
    if (SUCCEEDED(ctx->Map(stage, 0, D3D11_MAP_READ, 0, &map))) {
        const DWORD *line = (const DWORD *)((const char *)map.pData + (h / 2) * map.RowPitch);
        *left = line[w / 4] & 0xFFFFFFu;
        *right = line[w * 3 / 4] & 0xFFFFFFu;
        ctx->Unmap(stage, 0);
        ok = true;
    }
    stage->Release();
    return ok;
}

static bool gdiFill(ID3D11Texture2D *tex, const RECT &r, COLORREF colour, bool pixels)
{
    IDXGISurface1 *surf = nullptr;
    HDC hdc = nullptr;
    if (FAILED(tex->QueryInterface(__uuidof(IDXGISurface1), (void **)&surf))) return false;
    const bool ok = SUCCEEDED(surf->GetDC(FALSE, &hdc));
    if (ok) {
        if (pixels) {   /* drawn by the CPU, also with GDI hardware acceleration */
            for (LONG y = r.top; y < r.bottom; ++y)
                for (LONG x = r.left; x < r.right; ++x) SetPixel(hdc, x, y, colour);
        } else {
            HBRUSH brush = CreateSolidBrush(colour);
            FillRect(hdc, &r, brush);
            DeleteObject(brush);
        }
        GdiFlush();
        surf->ReleaseDC(nullptr);
    }
    surf->Release();
    return ok;
}

/* More of "GDI draws, D3D goes on": returns the number of wrong results. */
static int moreWrites(ID3D11Device *dev, ID3D11DeviceContext *ctx, ID3D11Texture2D *tex, const char *what)
{
    D3D11_TEXTURE2D_DESC td;
    tex->GetDesc(&td);
    const LONG w = (LONG)td.Width, h = (LONG)td.Height;
    ID3D11RenderTargetView *rtv = nullptr;
    dev->CreateRenderTargetView(tex, nullptr, &rtv);
    const float green[4] = {0, 1, 0, 1}, blue[4] = {0, 0, 1, 1};
    int bad = 0;
    DWORD l = 0, r = 0;
    auto check = [&](const char *name, DWORD wl, DWORD wr) {
        const bool ok = readBack(dev, ctx, tex, &l, &r) && l == wl && r == wr;
        if (!ok) ++bad;
        std::printf("%s, %s: 0x%06lx 0x%06lx (want 0x%06lx 0x%06lx) %s\n", what, name, l, r, wl, wr, ok ? "ok" : "WRONG");
    };
    const RECT left = {0, 0, w / 2, h}, right = {w / 2, 0, w, h}, spot = {w / 4 - 1, h / 2 - 1, w / 4 + 2, h / 2 + 2};

    ctx->ClearRenderTargetView(rtv, green);
    gdiFill(tex, left, RGB(0x20, 0x40, 0x60), false);
    check("fill, copy", 0x204060u, 0x00FF00u);

    ctx->ClearRenderTargetView(rtv, green);
    gdiFill(tex, spot, RGB(0x11, 0x22, 0x33), true);
    check("SetPixel, copy", 0x112233u, 0x00FF00u);

    /* Two DCs in a row: the second must not lose what the first drew. */
    ctx->ClearRenderTargetView(rtv, green);
    gdiFill(tex, left, RGB(0x20, 0x40, 0x60), false);
    gdiFill(tex, right, RGB(0x70, 0x50, 0x30), false);
    check("fill twice, copy", 0x204060u, 0x705030u);

    /* D3D clears one half after GDI: the other half stays GDI's. */
    ID3D11DeviceContext1 *ctx1 = nullptr;
    if (SUCCEEDED(ctx->QueryInterface(__uuidof(ID3D11DeviceContext1), (void **)&ctx1))) {
        ctx->ClearRenderTargetView(rtv, green);
        gdiFill(tex, left, RGB(0x20, 0x40, 0x60), false);
        ctx1->ClearView(rtv, blue, &right, 1);
        check("fill, clear the rest", 0x204060u, 0x0000FFu);
        ctx1->Release();
    }

    /* A whole clear after GDI wins. */
    gdiFill(tex, left, RGB(0x20, 0x40, 0x60), false);
    ctx->ClearRenderTargetView(rtv, blue);
    check("fill, clear all", 0x0000FFu, 0x0000FFu);

    /* A small update after GDI keeps the rest of its drawing. */
    ctx->ClearRenderTargetView(rtv, green);
    gdiFill(tex, left, RGB(0x20, 0x40, 0x60), false);
    DWORD px[16];
    for (DWORD &p : px) p = 0xFF445566u;
    const D3D11_BOX box = {(UINT)w * 3 / 4 - 1, (UINT)h / 2 - 1, 0, (UINT)w * 3 / 4 + 3, (UINT)h / 2 + 3, 1};
    ctx->UpdateSubresource(tex, 0, &box, px, 16, 0);
    check("fill, update a spot", 0x204060u, 0x445566u);
    rtv->Release();
    return bad;
}

/* The back buffer of a GDI-compatible swap chain. */
static int swapChain(ID3D11Device *dev, ID3D11DeviceContext *ctx, DXGI_SWAP_EFFECT effect, const char *what)
{
    IDXGIDevice *dxgi = nullptr;
    IDXGIAdapter *ad = nullptr;
    IDXGIFactory2 *factory = nullptr;
    dev->QueryInterface(__uuidof(IDXGIDevice), (void **)&dxgi);
    dxgi->GetAdapter(&ad);
    ad->GetParent(__uuidof(IDXGIFactory2), (void **)&factory);
    HWND wnd = CreateWindowExW(WS_EX_NOACTIVATE, L"STATIC", L"gdidc", WS_POPUP | WS_VISIBLE, 40, 40, 256, 128, nullptr,
                               nullptr, GetModuleHandleW(nullptr), nullptr);
    DXGI_SWAP_CHAIN_DESC1 sd = {};
    sd.Width = 256; sd.Height = 128;
    sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = effect == DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL ? 2 : 1;
    sd.SwapEffect = effect;
    sd.Flags = DXGI_SWAP_CHAIN_FLAG_GDI_COMPATIBLE;
    IDXGISwapChain1 *chain = nullptr;
    int bad = 0;
    const HRESULT hr = wnd ? factory->CreateSwapChainForHwnd(dev, wnd, &sd, nullptr, nullptr, &chain) : E_FAIL;
    if (FAILED(hr)) {
        std::printf("%s: no swap chain (0x%08lx), skipped\n", what, hr);
    } else {
        for (int frame = 0; frame < 3; ++frame) {
            ID3D11Texture2D *bb = nullptr;
            chain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void **)&bb);
            /* GDI reads the frame D3D drew. */
            ID3D11RenderTargetView *rtv = nullptr;
            dev->CreateRenderTargetView(bb, nullptr, &rtv);
            const float red[4] = {1, 0, 0, 1};
            ctx->ClearRenderTargetView(rtv, red);
            rtv->Release();
            IDXGISurface1 *surf = nullptr;
            HDC hdc = nullptr;
            bb->QueryInterface(__uuidof(IDXGISurface1), (void **)&surf);
            COLORREF px = CLR_INVALID;
            if (SUCCEEDED(surf->GetDC(FALSE, &hdc))) {
                px = GetPixel(hdc, 100, 60);
                surf->ReleaseDC(nullptr);
            }
            surf->Release();
            if (px != RGB(255, 0, 0)) ++bad;
            std::printf("%s, frame %d: GDI reads 0x%06lx (want 0x0000ff) %s\n", what, frame, px, px == RGB(255, 0, 0) ? "ok" : "WRONG");
            bad += moreWrites(dev, ctx, bb, what);
            /* GDI last, then the present: the window shows it. */
            const RECT all = {0, 0, 256, 128};
            gdiFill(bb, all, RGB(0x20, 0x40, 0x60), false);
            bb->Release();
            chain->Present(1, 0);
        }
        chain->Release();
    }
    if (wnd) DestroyWindow(wnd);
    ctx->ClearState();
    ctx->Flush();
    factory->Release(); ad->Release(); dxgi->Release();
    return bad;
}
int main(int argc, char **argv)
{
    const bool warp = argc > 1 && !std::strcmp(argv[1], "warp");
    IDXGIAdapter *adapter = warp ? nullptr : findAdapter(L"PowerVR");
    if (!warp && !adapter) { std::printf("FAIL no PowerVR adapter\n"); return 1; }

    ID3D11Device *dev11 = nullptr;
    ID3D11DeviceContext *ctx = nullptr;
    const D3D_FEATURE_LEVEL fl[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
    HRESULT hr = D3D11CreateDevice(adapter, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                   D3D11_CREATE_DEVICE_BGRA_SUPPORT, fl, 3, D3D11_SDK_VERSION, &dev11, nullptr, &ctx);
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
    hr = dev11->CreateTexture2D(&td, nullptr, &tex);
    if (FAILED(hr)) { std::printf("FAIL CreateTexture2D(GDI_COMPATIBLE) 0x%08lx\n", hr); return 1; }
    ID3D11RenderTargetView *rtv = nullptr;
    dev11->CreateRenderTargetView(tex, nullptr, &rtv);

    int bad = 0, badWrite = 0;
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

        /* GDI draws into the surface; D3D must read that afterwards. */
        surf = nullptr;
        tex->QueryInterface(__uuidof(IDXGISurface1), (void **)&surf);
        DWORD drawn = 0, kept = 0;
        if (SUCCEEDED(surf->GetDC(FALSE, &hdc))) {
            RECT half = {0, 0, (LONG)W / 2, (LONG)H};
            HBRUSH brush = CreateSolidBrush(RGB(0x20, 0x40, 0x60));
            FillRect(hdc, &half, brush);
            DeleteObject(brush);
            GdiFlush();
            surf->ReleaseDC(nullptr);
        }
        surf->Release();
        D3D11_TEXTURE2D_DESC sd = td;
        sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.MiscFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ID3D11Texture2D *stage = nullptr;
        D3D11_MAPPED_SUBRESOURCE map = {};
        if (SUCCEEDED(dev11->CreateTexture2D(&sd, nullptr, &stage))) {
            ctx->CopyResource(stage, tex);
            if (SUCCEEDED(ctx->Map(stage, 0, D3D11_MAP_READ, 0, &map))) {
                const DWORD *line = (const DWORD *)((const char *)map.pData + (H / 2) * map.RowPitch);
                drawn = line[W / 4] & 0xFFFFFFu;
                kept = line[W * 3 / 4] & 0xFFFFFFu;
                ctx->Unmap(stage, 0);
            }
            stage->Release();
        }
        const bool wok = drawn == 0x204060u && kept == wantBgr;
        if (!wok) ++badWrite;
        std::printf("   GDI fill read by D3D: 0x%06lx (want 0x204060), rest 0x%06lx (want 0x%06lx) %s\n",
                    drawn, kept, wantBgr, wok ? "ok" : "WRONG");
        SelectObject(mem, old);
        DeleteObject(dib);
        DeleteDC(mem);
    }
    int more = moreWrites(dev11, ctx, tex, "texture");
    more += swapChain(dev11, ctx, DXGI_SWAP_EFFECT_DISCARD, "blt swap chain");
    more += swapChain(dev11, ctx, DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL, "flip swap chain");
    std::printf("%s: %d/3 rounds wrong, %d/3 GDI drawings not seen by D3D, %d further results wrong\n", warp ? "warp" : "hw", bad, badWrite, more);
    return bad ? 2 : badWrite || more ? 3 : 0;
}
