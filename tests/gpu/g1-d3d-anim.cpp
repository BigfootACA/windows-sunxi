/* SPDX-License-Identifier: GPL-2.0-or-later */
// A window whose whole content changes every frame, for a fixed time: a load
// to measure the desktop frame rate with. Each frame clears the back buffer
// to the next colour of a slow cycle and presents it; the result file gets
// the frame rate the application saw and its frame times. What DWM made of
// it is read from the driver's trace (SHTIME publish lines of dwm.exe carry
// a time and a rate). Must run in an interactive session.
//
// usage: g1-d3d-anim.exe out.txt [hw|warp] [seconds] [width] [height] [case] [interval]
//   case = <fmt><count><effect> as in g1-d3d-swapchain (default b2x):
//          fmt r = R8G8B8A8, b = B8G8R8A8; count 1..3; effect d = DISCARD,
//          s = SEQUENTIAL, f = FLIP_SEQUENTIAL, x = FLIP_DISCARD
//   interval = Present sync interval: 1 (default) or 0 (as fast as it goes)
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <algorithm>
#include <cmath>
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
        if (!found && std::wcsstr(desc.Description, needle)) found = adapter;
        else adapter->Release();
    }
    factory->Release();
    return found;
}

static double nowMs()
{
    static LARGE_INTEGER freq;
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart * 1000.0 / (double)freq.QuadPart;
}

static void pump()
{
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::printf("usage: %s out.txt [hw|warp] [seconds] [width] [height] [case] [interval]\n", argv[0]);
        return 2;
    }
    FILE *out = std::fopen(argv[1], "w");
    if (!out) return 2;
    const bool warp = argc > 2 && !std::strcmp(argv[2], "warp");
    const double seconds = argc > 3 ? std::max(1.0, std::atof(argv[3])) : 10.0;
    const UINT W = argc > 4 ? (UINT)std::atoi(argv[4]) : 800u;
    const UINT H = argc > 5 ? (UINT)std::atoi(argv[5]) : 600u;
    const char *spec = argc > 6 ? argv[6] : "b2x";
    const UINT interval = argc > 7 ? (UINT)std::atoi(argv[7]) : 1u;
    if (std::strlen(spec) != 3 || spec[1] < '1' || spec[1] > '3' || W < 16u || H < 16u) {
        std::fprintf(out, "FAIL bad arguments\n");
        std::fclose(out);
        return 2;
    }
    const DXGI_FORMAT fmt = spec[0] == 'b' ? DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
    DXGI_SWAP_EFFECT effect = DXGI_SWAP_EFFECT_DISCARD;
    if (spec[2] == 's') effect = DXGI_SWAP_EFFECT_SEQUENTIAL;
    if (spec[2] == 'f') effect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    if (spec[2] == 'x') effect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    const bool flip = effect == DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL || effect == DXGI_SWAP_EFFECT_FLIP_DISCARD;

    WNDCLASSW wc = {};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"g1anim";
    RegisterClassW(&wc);
    HWND hwnd = CreateWindowExW(WS_EX_TOPMOST, L"g1anim", L"g1-d3d-anim", WS_POPUP | WS_VISIBLE,
                                100, 100, (int)W, (int)H, nullptr, nullptr, wc.hInstance, nullptr);
    pump();

    {
        // From the creation of the process to here: the loader and the window.
        FILETIME created, exited, kernel, user, nowFt;
        if (GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) {
            GetSystemTimeAsFileTime(&nowFt);
            const ULONGLONG a = ((ULONGLONG)created.dwHighDateTime << 32) | created.dwLowDateTime;
            const ULONGLONG b = ((ULONGLONG)nowFt.dwHighDateTime << 32) | nowFt.dwLowDateTime;
            std::fprintf(out, "process start to window ms: %.0f\n", (double)(b - a) / 10000.0);
            std::fflush(out);
        }
    }
    const double startMs = nowMs();
    IDXGIAdapter *adapter = warp ? nullptr : findAdapter(L"Allwinner");
    const double adapterMs = nowMs();
    if (!warp && !adapter) {
        std::fprintf(out, "FAIL no Allwinner adapter\n");
        std::fclose(out);
        return 1;
    }
    DXGI_SWAP_CHAIN_DESC scd = {};
    scd.BufferCount = (UINT)(spec[1] - '0');
    scd.BufferDesc.Width = W;
    scd.BufferDesc.Height = H;
    scd.BufferDesc.Format = fmt;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.OutputWindow = hwnd;
    scd.SampleDesc.Count = 1;
    scd.Windowed = TRUE;
    scd.SwapEffect = effect;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
    IDXGISwapChain *swap = nullptr;
    ID3D11Device *dev = nullptr;
    ID3D11DeviceContext *ctx = nullptr;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(adapter, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_UNKNOWN,
                                               nullptr, 0, levels, 3, D3D11_SDK_VERSION, &scd, &swap, &dev,
                                               nullptr, &ctx);
    if (FAILED(hr)) {
        std::fprintf(out, "FAIL create device and swap chain 0x%08lx\n", (unsigned long)hr);
        std::fclose(out);
        return 1;
    }

    const double deviceMs = nowMs();
    ID3D11Texture2D *back = nullptr;
    ID3D11RenderTargetView *rtv = nullptr;
    swap->GetBuffer(0, __uuidof(ID3D11Texture2D), (void **)&back);
    dev->CreateRenderTargetView(back, nullptr, &rtv);
    // What starting up costs: finding the adapter (loads DXGI), then the
    // device with its swap chain (loads the user-mode driver).
    std::fprintf(out, "startup ms: adapter %.0f, device and swap chain %.0f\n", adapterMs - startMs,
                 deviceMs - adapterMs);
    std::fflush(out);

    std::vector<double> ms;
    unsigned failed = 0;
    HRESULT lastFail = S_OK;
    const double begin = nowMs();
    double last = begin;
    while (last - begin < seconds * 1000.0) {
        if (flip) {
            // The flip model hands out another buffer as buffer 0 after each present.
            if (rtv) rtv->Release();
            if (back) back->Release();
            back = nullptr;
            rtv = nullptr;
            swap->GetBuffer(0, __uuidof(ID3D11Texture2D), (void **)&back);
            if (back) dev->CreateRenderTargetView(back, nullptr, &rtv);
        }
        if (!rtv) { ++failed; break; }
        // One colour cycle every two seconds: any two consecutive frames differ.
        const double phase = (last - begin) / 2000.0 * 6.283185307179586;
        const float colour[4] = {(float)(0.5 + 0.5 * std::sin(phase)), (float)(0.5 + 0.5 * std::sin(phase + 2.094)),
                                 (float)(0.5 + 0.5 * std::sin(phase + 4.189)), 1.0f};
        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        ctx->ClearRenderTargetView(rtv, colour);
        const HRESULT phr = swap->Present(interval, 0);
        if (FAILED(phr)) { ++failed; lastFail = phr; }
        pump();
        const double now = nowMs();
        if (ms.empty()) {
            std::fprintf(out, "first frame ms: %.0f\n", now - last);
            std::fflush(out);
        }
        ms.push_back(now - last);
        last = now;
    }
    const double total = last - begin;
    const HRESULT removed = dev->GetDeviceRemovedReason();

    std::sort(ms.begin(), ms.end());
    if (ms.empty()) {
        std::fprintf(out, "FAIL no frame presented (case %s)\n", spec);
    } else {
        std::fprintf(out, "%s %ux%u case %s interval %u: %u frames in %.1f ms, %.1f fps; "
                     "frame ms min %.2f median %.2f p90 %.2f max %.2f; failed presents %u (last 0x%08lx); removed 0x%08lx\n",
                     warp ? "warp" : "hw", W, H, spec, interval, (unsigned)ms.size(), total,
                     1000.0 * (double)ms.size() / total, ms.front(), ms[ms.size() / 2], ms[ms.size() * 9 / 10],
                     ms.back(), failed, (unsigned long)lastFail, (unsigned long)removed);
    }
    std::fclose(out);
    if (rtv) rtv->Release();
    if (back) back->Release();
    swap->Release();
    ctx->Release();
    dev->Release();
    if (adapter) adapter->Release();
    DestroyWindow(hwnd);
    pump();
    return removed == S_OK && !failed ? 0 : 1;
}
