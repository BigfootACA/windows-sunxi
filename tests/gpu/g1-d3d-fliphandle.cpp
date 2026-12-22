/* SPDX-License-Identifier: GPL-2.0-or-later */
// Can a flip-model swap chain buffer on the sunxi GPU be shared (legacy KMT
// handle)? A WGL ICD on the PowerVR Gallium driver would render straight into
// these buffers if it can import them (zero-copy GL presents).
//
// usage: g1-d3d-fliphandle.exe   (needs a desktop session)

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <cstdio>
#include <cwchar>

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

int main()
{
    IDXGIAdapter *adapter = findAdapter(L"PowerVR");
    if (!adapter) { std::printf("FAIL no PowerVR adapter\n"); return 1; }
    ID3D11Device *dev = nullptr;
    ID3D11DeviceContext *ctx = nullptr;
    const D3D_FEATURE_LEVEL fl[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
    HRESULT hr = D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                   fl, 3, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    if (FAILED(hr)) { std::printf("FAIL D3D11CreateDevice 0x%08lx\n", hr); return 1; }

    WNDCLASSW wc = {};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"fliphandle";
    RegisterClassW(&wc);
    HWND hwnd = CreateWindowW(L"fliphandle", L"fliphandle", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 100, 100, 320, 240,
                              nullptr, nullptr, wc.hInstance, nullptr);

    IDXGIFactory2 *factory = nullptr;
    adapter->GetParent(__uuidof(IDXGIFactory2), (void **)&factory);
    for (int effect = 0; effect < 2; ++effect) {
        DXGI_SWAP_CHAIN_DESC1 sd = {};
        sd.Width = 256; sd.Height = 128;
        sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 2;
        sd.SwapEffect = effect ? DXGI_SWAP_EFFECT_FLIP_DISCARD : DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        IDXGISwapChain1 *swap = nullptr;
        hr = factory->CreateSwapChainForHwnd(dev, hwnd, &sd, nullptr, nullptr, &swap);
        if (FAILED(hr)) { std::printf("%s: CreateSwapChainForHwnd 0x%08lx\n", effect ? "FLIP_DISCARD" : "FLIP_SEQUENTIAL", hr); continue; }
        for (UINT i = 0; i < 2; ++i) {
            ID3D11Texture2D *tex = nullptr;
            hr = swap->GetBuffer(i, __uuidof(ID3D11Texture2D), (void **)&tex);
            if (FAILED(hr)) { std::printf("  buffer %u: GetBuffer 0x%08lx\n", i, hr); continue; }
            D3D11_TEXTURE2D_DESC td;
            tex->GetDesc(&td);
            IDXGIResource *res = nullptr;
            tex->QueryInterface(__uuidof(IDXGIResource), (void **)&res);
            HANDLE h = nullptr;
            hr = res ? res->GetSharedHandle(&h) : E_NOINTERFACE;
            std::printf("%s buffer %u: misc 0x%x bind 0x%x, GetSharedHandle 0x%08lx handle %p\n",
                        effect ? "FLIP_DISCARD" : "FLIP_SEQUENTIAL", i, td.MiscFlags, td.BindFlags, hr, h);
            if (res) res->Release();
            tex->Release();
        }
        swap->Release();
    }
    factory->Release();
    DestroyWindow(hwnd);
    return 0;
}
