/* SPDX-License-Identifier: MIT */
/*
 * g1-d3d9-present.cpp: what a windowed Direct3D 9 present puts on the screen.
 * Each frame has four quadrants of different colours; after a few presents the
 * screen (GDI, after DWM) has to show them, also after the window moved, after
 * a present of a part of the back buffer, and in GetRenderTargetData. Then the
 * rate of presents without vsync.
 *
 *   g1-d3d9-present.exe out.txt [seconds=2]      in the desktop session
 *   aarch64-w64-mingw32-clang++ -O2 -static g1-d3d9-present.cpp -ld3d9 -ldwmapi -lgdi32 -luser32
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d9.h>
#include <dwmapi.h>
#include <cstdio>
#include <cstdlib>

static FILE *g_out;
static int g_fail;

static bool Near(COLORREF p, D3DCOLOR c)
{
    return abs(GetRValue(p) - (int)((c >> 16) & 255)) <= 6 && abs(GetGValue(p) - (int)((c >> 8) & 255)) <= 6 &&
           abs(GetBValue(p) - (int)(c & 255)) <= 6;
}

static void Pump()
{
    MSG m;
    while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
}

static void Draw(IDirect3DDevice9 *dev, int w, int h, const D3DCOLOR c[4])
{
    for (int i = 0; i < 4; ++i) {
        const D3DRECT r = {(i & 1) * w / 2, (i >> 1) * h / 2, ((i & 1) + 1) * w / 2, ((i >> 1) + 1) * h / 2};
        dev->Clear(1, &r, D3DCLEAR_TARGET, c[i], 1.0f, 0);
    }
}

/* The four quadrants on the screen: their centres and the pixels at the outer corners. */
static void Check(HWND hwnd, int w, int h, const D3DCOLOR c[4], const char *what)
{
    Pump();
    DwmFlush();
    DwmFlush();
    POINT o = {0, 0};
    ClientToScreen(hwnd, &o);
    HDC dc = GetDC(nullptr);
    bool ok = true;
    char got[128];
    int n = 0;
    for (int i = 0; i < 4; ++i) {
        const COLORREF mid = GetPixel(dc, o.x + (i & 1) * w / 2 + w / 4, o.y + (i >> 1) * h / 2 + h / 4);
        const COLORREF edge = GetPixel(dc, o.x + ((i & 1) ? w - 1 : 0), o.y + ((i >> 1) ? h / 2 + 2 : 0));
        ok = ok && Near(mid, c[i]) && Near(edge, c[i]);
        n += snprintf(got + n, sizeof(got) - n, " %06lx/%06lx", mid, edge);
    }
    ReleaseDC(nullptr, dc);
    if (!ok) ++g_fail;
    fprintf(g_out, "  %-28s%s -> %s\n", what, got, ok ? "OK" : "FAIL");
}

int main(int argc, char **argv)
{
    if (argc < 2 || !(g_out = fopen(argv[1], "w"))) return 2;
    const double seconds = argc > 2 ? atof(argv[2]) : 2.0;
    SetProcessDPIAware();
    WNDCLASSW wc = {};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"g1d3d9present";
    RegisterClassW(&wc);
    IDirect3D9 *d3d = Direct3DCreate9(D3D_SDK_VERSION);
    if (!d3d) return 3;
    static const struct { D3DFORMAT f; D3DSWAPEFFECT e; int w, h; const char *name; } kinds[] = {
        {D3DFMT_X8R8G8B8, D3DSWAPEFFECT_DISCARD, 640, 480, "X8 discard 640x480"},
        {D3DFMT_A8R8G8B8, D3DSWAPEFFECT_DISCARD, 501, 333, "A8 discard 501x333"},
        {D3DFMT_X8R8G8B8, D3DSWAPEFFECT_COPY, 640, 480, "X8 copy 640x480"},
        {D3DFMT_UNKNOWN, D3DSWAPEFFECT_DISCARD, 1600, 900, "default discard 1600x900"},
    };
    for (const auto &k : kinds) {
        RECT r = {0, 0, k.w, k.h};
        const DWORD style = WS_OVERLAPPEDWINDOW & ~WS_THICKFRAME;
        AdjustWindowRect(&r, style, FALSE);
        HWND hwnd = CreateWindowExW(WS_EX_TOPMOST, wc.lpszClassName, L"g1-d3d9-present", style, 60, 40,
                                    r.right - r.left, r.bottom - r.top, nullptr, nullptr, wc.hInstance, nullptr);
        const BOOL still = TRUE;   /* no fade-in: it mixes the colours with what is behind */
        DwmSetWindowAttribute(hwnd, DWMWA_TRANSITIONS_FORCEDISABLED, &still, sizeof(still));
        ShowWindow(hwnd, SW_SHOWNORMAL);
        SetForegroundWindow(hwnd);
        Pump();
        D3DPRESENT_PARAMETERS pp = {};
        pp.BackBufferWidth = k.w;
        pp.BackBufferHeight = k.h;
        pp.BackBufferFormat = k.f;
        pp.BackBufferCount = 1;
        pp.SwapEffect = k.e;
        pp.hDeviceWindow = hwnd;
        pp.Windowed = TRUE;
        pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
        IDirect3DDevice9 *dev = nullptr;
        HRESULT hr = d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hwnd, D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &dev);
        fprintf(g_out, "%s: CreateDevice 0x%08lx\n", k.name, (unsigned long)hr);
        if (FAILED(hr)) {
            ++g_fail;
            DestroyWindow(hwnd);
            continue;
        }
        static const D3DCOLOR a[4] = {0xFFFF0000, 0x0000C000, 0xFF0000FF, 0x00E0E000};
        static const D3DCOLOR b[4] = {0x0000A0A0, 0xFF804020, 0x00C000C0, 0xFF202020};
        for (int i = 0; i < 6; ++i) {
            Draw(dev, k.w, k.h, i & 1 ? b : a);
            hr = dev->Present(nullptr, nullptr, nullptr, nullptr);
        }
        Check(hwnd, k.w, k.h, b, "6 presents");
        Draw(dev, k.w, k.h, a);
        dev->Present(nullptr, nullptr, nullptr, nullptr);
        Check(hwnd, k.w, k.h, a, "one more");
        SetWindowPos(hwnd, nullptr, 131, 77, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
        Check(hwnd, k.w, k.h, a, "window moved");
        for (int i = 0; i < 3; ++i) {
            Draw(dev, k.w, k.h, i & 1 ? a : b);
            dev->Present(nullptr, nullptr, nullptr, nullptr);
        }
        Check(hwnd, k.w, k.h, b, "3 presents there");
        /* The readback path. */
        IDirect3DSurface9 *bb = nullptr, *sys = nullptr;
        Draw(dev, k.w, k.h, a);
        D3DSURFACE_DESC d = {};
        if (SUCCEEDED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) && SUCCEEDED(bb->GetDesc(&d)) &&
            SUCCEEDED(dev->CreateOffscreenPlainSurface(d.Width, d.Height, d.Format, D3DPOOL_SYSTEMMEM, &sys, nullptr)) &&
            SUCCEEDED(dev->GetRenderTargetData(bb, sys))) {
            D3DLOCKED_RECT lr = {};
            bool ok = SUCCEEDED(sys->LockRect(&lr, nullptr, D3DLOCK_READONLY));
            for (int i = 0; ok && i < 4; ++i) {
                const DWORD p = ((DWORD *)((BYTE *)lr.pBits + ((i >> 1) * k.h / 2 + k.h / 4) * lr.Pitch))[(i & 1) * k.w / 2 + k.w / 4];
                ok = ((p ^ a[i]) & 0xFFFFFF) == 0;
            }
            sys->UnlockRect();
            LARGE_INTEGER q0, q1, f;
            QueryPerformanceFrequency(&f);
            QueryPerformanceCounter(&q0);
            for (int i = 0; i < 40; ++i) {
                Draw(dev, k.w, k.h, i & 1 ? a : b);
                dev->GetRenderTargetData(bb, sys);
                sys->LockRect(&lr, nullptr, D3DLOCK_READONLY);
                sys->UnlockRect();
            }
            QueryPerformanceCounter(&q1);
            if (!ok) ++g_fail;
            fprintf(g_out, "  %-28s %.2f ms each -> %s\n", "GetRenderTargetData", (q1.QuadPart - q0.QuadPart) * 1000.0 / f.QuadPart / 40, ok ? "OK" : "FAIL");
        }
        if (sys) sys->Release();
        if (bb) bb->Release();
        LARGE_INTEGER q0, q1, f;
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&q0);
        int frames = 0;
        double t = 0.0;
        while (t < seconds) {
            Draw(dev, k.w, k.h, frames & 1 ? a : b);
            if (FAILED(dev->Present(nullptr, nullptr, nullptr, nullptr))) break;
            Pump();
            ++frames;
            QueryPerformanceCounter(&q1);
            t = (double)(q1.QuadPart - q0.QuadPart) / f.QuadPart;
        }
        fprintf(g_out, "  %-28s %.1f fps\n", "presents without vsync", frames / t);
        /* Part of the back buffer, for COPY only: the bottom right quadrant goes to the top left. */
        if (k.e == D3DSWAPEFFECT_COPY) {
            Draw(dev, k.w, k.h, a);
            dev->Present(nullptr, nullptr, nullptr, nullptr);
            Draw(dev, k.w, k.h, b);
            const RECT s = {k.w / 2, k.h / 2, k.w, k.h}, t2 = {0, 0, k.w / 2, k.h / 2};
            hr = dev->Present(&s, &t2, nullptr, nullptr);
            const D3DCOLOR mix[4] = {b[3], a[1], a[2], a[3]};
            Check(hwnd, k.w, k.h, mix, "part of the buffer");
        }
        dev->Release();
        DestroyWindow(hwnd);
        Pump();
        fflush(g_out);
    }
    d3d->Release();
    fprintf(g_out, "%s (%d failures)\n", g_fail ? "FAIL" : "PASS", g_fail);
    fclose(g_out);
    return g_fail ? 1 : 0;
}
