/* SPDX-License-Identifier: GPL-2.0-or-later */
// Windowed D3D11 swapchain present check on the sunxi GPU. Clears the back
// buffer to a known colour, presents a few frames and reads the composed
// screen back at the window centre (GetDC(NULL) + GetPixel), for each
// combination given on the command line. Must run in an interactive session.
//
// usage: g1-d3d-swapchain.exe out.txt [hw|warp] [cases...]
//   case = <fmt><count><effect>: fmt r = R8G8B8A8, b = B8G8R8A8;
//          count 1..3; effect d = DISCARD, s = SEQUENTIAL, f = FLIP_SEQUENTIAL,
//          x = FLIP_DISCARD. Default cases: r1d b1d r2d b2d b2f b2x r2x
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

static void pump()
{
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

static void runCase(FILE *out, bool warp, const char *spec)
{
    if (std::strlen(spec) != 3) { std::fprintf(out, "%s: bad case\n", spec); return; }
    const DXGI_FORMAT fmt = spec[0] == 'b' ? DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
    const UINT count = (UINT)(spec[1] - '0');
    DXGI_SWAP_EFFECT effect = DXGI_SWAP_EFFECT_DISCARD;
    if (spec[2] == 's') effect = DXGI_SWAP_EFFECT_SEQUENTIAL;
    if (spec[2] == 'f') effect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    if (spec[2] == 'x') effect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

    HWND hwnd = CreateWindowExW(WS_EX_TOPMOST, L"g1sc", L"g1-d3d-swapchain", WS_POPUP | WS_VISIBLE,
                                200, 200, 320, 240, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    pump();

    IDXGIAdapter *adapter = warp ? nullptr : findAdapter(L"Allwinner");
    DXGI_SWAP_CHAIN_DESC scd = {};
    scd.BufferCount = count;
    scd.BufferDesc.Width = 320;
    scd.BufferDesc.Height = 240;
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
    HRESULT hr = D3D11CreateDeviceAndSwapChain(adapter, warp ? D3D_DRIVER_TYPE_WARP : (adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE),
                                               nullptr, 0, levels, 3, D3D11_SDK_VERSION, &scd, &swap, &dev, nullptr, &ctx);
    if (FAILED(hr)) {
        std::fprintf(out, "%s: create failed 0x%08lx\n", spec, (unsigned long)hr);
        DestroyWindow(hwnd);
        if (adapter) adapter->Release();
        return;
    }
    ID3D11Texture2D *back = nullptr;
    swap->GetBuffer(0, __uuidof(ID3D11Texture2D), (void **)&back);
    ID3D11RenderTargetView *rtv = nullptr;
    dev->CreateRenderTargetView(back, nullptr, &rtv);
    const float red[4] = {1.0f, 0.0f, 0.0f, 1.0f};
    HRESULT phr = S_OK;
    for (int i = 0; i < 8; ++i) {
        if (effect == DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL || effect == DXGI_SWAP_EFFECT_FLIP_DISCARD) {
            if (rtv) rtv->Release();
            if (back) back->Release();
            swap->GetBuffer(0, __uuidof(ID3D11Texture2D), (void **)&back);
            dev->CreateRenderTargetView(back, nullptr, &rtv);
        }
        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        ctx->ClearRenderTargetView(rtv, red);
        phr = swap->Present(0, 0);
        pump();
        Sleep(60);
    }
    Sleep(300);
    pump();
    HDC screen = GetDC(nullptr);
    const COLORREF c = GetPixel(screen, 200 + 160, 200 + 120);
    ReleaseDC(nullptr, screen);
    std::fprintf(out, "%s: present 0x%08lx pixel r=%u g=%u b=%u -> %s\n", spec, (unsigned long)phr,
                 GetRValue(c), GetGValue(c), GetBValue(c),
                 (GetRValue(c) > 200 && GetGValue(c) < 40 && GetBValue(c) < 40) ? "OK" : "WRONG");
    std::fflush(out);
    rtv->Release();
    back->Release();
    swap->Release();
    ctx->Release();
    dev->Release();
    if (adapter) adapter->Release();
    DestroyWindow(hwnd);
    pump();
}

int main(int argc, char **argv)
{
    if (argc < 2) { std::printf("usage: %s out.txt [hw|warp] [cases...]\n", argv[0]); return 2; }
    SetProcessDPIAware();
    FILE *out = std::fopen(argv[1], "w");
    if (!out) return 1;
    const bool warp = argc > 2 && !std::strcmp(argv[2], "warp");
    WNDCLASSW wc = {};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"g1sc";
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    RegisterClassW(&wc);
    static const char *defaults[] = {"r1d", "b1d", "r2d", "b2d", "b2f", "b2x", "r2x"};
    if (argc > 3) {
        for (int i = 3; i < argc; ++i) runCase(out, warp, argv[i]);
    } else {
        for (const char *spec : defaults) runCase(out, warp, spec);
    }
    std::fclose(out);
    return 0;
}
