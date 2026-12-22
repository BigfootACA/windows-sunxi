/* SPDX-License-Identifier: GPL-2.0-or-later */
// Print D3D11 CheckFormatSupport flags for formats Direct2D uses, on the
// sunxi GPU or WARP, to spot capabilities D2D needs but we do not report.
//
// usage: g1-d3d-fmtcaps.exe hw|warp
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

int main(int argc, char **argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    const bool warp = argc > 1 && !std::strcmp(argv[1], "warp");
    IDXGIAdapter *adapter = warp ? nullptr : findAdapter(L"PowerVR");
    if (!warp && !adapter) adapter = findAdapter(L"Allwinner");
    if (!warp && !adapter) { std::printf("FAIL no PowerVR/Allwinner adapter\n"); return 1; }
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
    ID3D11Device *dev = nullptr;
    D3D_FEATURE_LEVEL fl;
    HRESULT hr = D3D11CreateDevice(adapter, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                   D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 3, D3D11_SDK_VERSION, &dev, &fl, nullptr);
    if (FAILED(hr)) { std::printf("FAIL device 0x%08lx\n", (unsigned long)hr); return 1; }
    std::printf("%s fl=0x%x\n", warp ? "warp" : "hw", (unsigned)fl);
    struct { DXGI_FORMAT f; const char *n; } fmts[] = {
        {DXGI_FORMAT_A8_UNORM, "A8_UNORM"},
        {DXGI_FORMAT_R8_UNORM, "R8_UNORM"},
        {DXGI_FORMAT_R8G8_UNORM, "R8G8_UNORM"},
        {DXGI_FORMAT_B8G8R8A8_UNORM, "B8G8R8A8_UNORM"},
        {DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, "B8G8R8A8_SRGB"},
        {DXGI_FORMAT_R8G8B8A8_UNORM, "R8G8B8A8_UNORM"},
        {DXGI_FORMAT_R16G16B16A16_FLOAT, "RGBA16F"},
        {DXGI_FORMAT_R16_FLOAT, "R16F"},
        {DXGI_FORMAT_R32_FLOAT, "R32F"},
        {DXGI_FORMAT_R8_UINT, "R8_UINT"},
        {DXGI_FORMAT_R32_UINT, "R32_UINT"},
        {DXGI_FORMAT_B5G6R5_UNORM, "B5G6R5"},
        {DXGI_FORMAT_BC1_UNORM, "BC1"},
        {DXGI_FORMAT_BC2_UNORM, "BC2"},
        {DXGI_FORMAT_BC3_UNORM, "BC3"},
        {DXGI_FORMAT_BC4_UNORM, "BC4"},
        {DXGI_FORMAT_BC5_UNORM, "BC5"},
        {DXGI_FORMAT_BC6H_UF16, "BC6H_UF16"},
        {DXGI_FORMAT_BC7_UNORM, "BC7"},
    };
    struct { UINT bit; const char *n; } bits[] = {
        {D3D11_FORMAT_SUPPORT_BUFFER, "buf"},
        {D3D11_FORMAT_SUPPORT_TEXTURE2D, "tex2d"},
        {D3D11_FORMAT_SUPPORT_SHADER_LOAD, "load"},
        {D3D11_FORMAT_SUPPORT_SHADER_SAMPLE, "sample"},
        {D3D11_FORMAT_SUPPORT_MIP, "mip"},
        {D3D11_FORMAT_SUPPORT_RENDER_TARGET, "rt"},
        {D3D11_FORMAT_SUPPORT_BLENDABLE, "blend"},
        {D3D11_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET, "msrt"},
        {D3D11_FORMAT_SUPPORT_MULTISAMPLE_RESOLVE, "msresolve"},
        {D3D11_FORMAT_SUPPORT_DISPLAY, "display"},
        {D3D11_FORMAT_SUPPORT_CPU_LOCKABLE, "cpulock"},
        {D3D11_FORMAT_SUPPORT_SHADER_GATHER, "gather"},
    };
    for (auto &f : fmts) {
        UINT s = 0;
        hr = dev->CheckFormatSupport(f.f, &s);
        std::printf("%-16s 0x%08x", f.n, s);
        for (auto &b : bits)
            if (s & b.bit) std::printf(" %s", b.n);
        UINT q = 0;
        if (SUCCEEDED(dev->CheckMultisampleQualityLevels(f.f, 4, &q)) && q)
            std::printf(" ms4q=%u", q);
        std::printf("\n");
    }
    D3D11_FEATURE_DATA_D3D10_X_HARDWARE_OPTIONS o = {};
    dev->CheckFeatureSupport(D3D11_FEATURE_D3D10_X_HARDWARE_OPTIONS, &o, sizeof(o));
    D3D11_FEATURE_DATA_D3D11_OPTIONS o11 = {};
    dev->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS, &o11, sizeof(o11));
    std::printf("cs4x=%d mapNoOverwriteSRV=%d clearView=%d copyWithOverlap=%d\n",
                o.ComputeShaders_Plus_RawAndStructuredBuffers_Via_Shader_4_x,
                o11.MapNoOverwriteOnDynamicBufferSRV, o11.ClearView, o11.CopyWithOverlap);
    return 0;
}
