/* SPDX-License-Identifier: GPL-2.0-or-later */
// Direct3D 9 surfaces and GDI (IDirect3DSurface9::GetDC): GDI must read what Direct3D drew, and Direct3D must find what
// GDI drew. Needs the desktop session.
//
// Exit code: the number of wrong results.

#include <windows.h>
#include <d3d9.h>
#include <cstdio>

static int bad = 0;

static void check(const char *what, const char *name, DWORD got, DWORD want)
{
    const bool ok = (got & 0xFFFFFFu) == want;
    if (!ok) ++bad;
    std::printf("%s, %s: 0x%06lx (want 0x%06lx) %s\n", what, name, got & 0xFFFFFFu, want, ok ? "ok" : "WRONG");
}

static void test(IDirect3DDevice9 *dev, IDirect3DSurface9 *s, const char *what)
{
    D3DSURFACE_DESC d;
    s->GetDesc(&d);
    const LONG w = (LONG)d.Width, h = (LONG)d.Height;
    IDirect3DSurface9 *sys = nullptr;
    dev->CreateOffscreenPlainSurface(d.Width, d.Height, d.Format, D3DPOOL_SYSTEMMEM, &sys, nullptr);
    for (int round = 0; round < 3; ++round) {
        if (d.Pool == D3DPOOL_DEFAULT) {
            dev->ColorFill(s, nullptr, 0xFF00FF00u);
        } else {
            D3DLOCKED_RECT lr;
            if (SUCCEEDED(s->LockRect(&lr, nullptr, 0))) {
                for (LONG y = 0; y < h; ++y)
                    for (LONG x = 0; x < w; ++x) ((DWORD *)((char *)lr.pBits + y * lr.Pitch))[x] = 0xFF00FF00u;
                s->UnlockRect();
            }
        }
        HDC hdc = nullptr;
        const HRESULT hr = s->GetDC(&hdc);
        if (FAILED(hr)) { std::printf("%s: GetDC 0x%08lx, skipped\n", what, hr); break; }
        const COLORREF px = GetPixel(hdc, w / 4, h / 2);
        const RECT left = {0, 0, w / 2, h};
        HBRUSH brush = CreateSolidBrush(RGB(0x20, 0x40, 0x60));
        FillRect(hdc, &left, brush);
        DeleteObject(brush);
        SetPixel(hdc, w * 3 / 4, h / 2, RGB(0x11, 0x22, 0x33));
        GdiFlush();
        s->ReleaseDC(hdc);
        check(what, "GDI reads", px, 0x00FF00u);
        IDirect3DSurface9 *from = s;
        if (d.Usage & D3DUSAGE_RENDERTARGET) {
            from = SUCCEEDED(dev->GetRenderTargetData(s, sys)) ? sys : nullptr;
        }
        D3DLOCKED_RECT lr;
        if (!from || FAILED(from->LockRect(&lr, nullptr, D3DLOCK_READONLY))) {
            std::printf("%s: no read back\n", what);
            ++bad;
            break;
        }
        const DWORD *line = (const DWORD *)((const char *)lr.pBits + (h / 2) * lr.Pitch);
        check(what, "GDI fill", line[w / 4], 0x204060u);
        check(what, "GDI pixel", line[w * 3 / 4], 0x112233u);
        check(what, "the rest", line[w * 3 / 4 + 8], 0x00FF00u);
        from->UnlockRect();
    }
    if (sys) sys->Release();
}

int main()
{
    HWND wnd = CreateWindowExW(WS_EX_NOACTIVATE, L"STATIC", L"getdc", WS_POPUP | WS_VISIBLE, 40, 40, 256, 128, nullptr, nullptr,
                               GetModuleHandleW(nullptr), nullptr);
    IDirect3D9Ex *d3d = nullptr;
    if (FAILED(Direct3DCreate9Ex(D3D_SDK_VERSION, &d3d))) { std::printf("FAIL no Direct3D 9\n"); return 100; }
    for (int ex = 0; ex < 2; ++ex) {
        D3DPRESENT_PARAMETERS pp = {};
        pp.BackBufferWidth = 256; pp.BackBufferHeight = 128;
        pp.BackBufferFormat = D3DFMT_X8R8G8B8;
        pp.BackBufferCount = 1;
        pp.SwapEffect = D3DSWAPEFFECT_COPY;
        pp.hDeviceWindow = wnd;
        pp.Windowed = TRUE;
        pp.Flags = D3DPRESENTFLAG_LOCKABLE_BACKBUFFER;
        IDirect3DDevice9 *dev = nullptr;
        IDirect3D9 *plain = ex ? nullptr : Direct3DCreate9(D3D_SDK_VERSION);
        const HRESULT hr = ex ? d3d->CreateDeviceEx(0, D3DDEVTYPE_HAL, wnd, D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, nullptr,
                                                    (IDirect3DDevice9Ex **)&dev)
                              : plain->CreateDevice(0, D3DDEVTYPE_HAL, wnd, D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &dev);
        if (FAILED(hr)) { std::printf("FAIL CreateDevice%s 0x%08lx\n", ex ? "Ex" : "", hr); return 100; }
        char name[64];
        IDirect3DSurface9 *s = nullptr;
        const char *pre = ex ? "9Ex" : "9";
        std::snprintf(name, sizeof name, "%s back buffer", pre);
        if (SUCCEEDED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &s))) { test(dev, s, name); s->Release(); }
        std::snprintf(name, sizeof name, "%s lockable render target", pre);
        if (SUCCEEDED(dev->CreateRenderTarget(256, 128, D3DFMT_X8R8G8B8, D3DMULTISAMPLE_NONE, 0, TRUE, &s, nullptr))) { test(dev, s, name); s->Release(); }
        std::snprintf(name, sizeof name, "%s offscreen plain, default pool", pre);
        if (SUCCEEDED(dev->CreateOffscreenPlainSurface(256, 128, D3DFMT_X8R8G8B8, D3DPOOL_DEFAULT, &s, nullptr))) { test(dev, s, name); s->Release(); }
        std::snprintf(name, sizeof name, "%s offscreen plain, system memory", pre);
        if (SUCCEEDED(dev->CreateOffscreenPlainSurface(256, 128, D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, &s, nullptr))) { test(dev, s, name); s->Release(); }
        dev->Release();
        if (plain) plain->Release();
    }
    d3d->Release();
    std::printf("%d wrong\n", bad);
    return bad > 99 ? 99 : bad;
}
