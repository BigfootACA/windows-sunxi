// SPDX-License-Identifier: MIT
// Flip-model present rate (docs/bringup/zero-copy-surfaces.md): a borderless
// window covering the screen, a DXGI_SWAP_EFFECT_FLIP_DISCARD (or DISCARD)
// swap chain, a cheap animated scene (moving bars), Present(1 or 0) for N
// seconds; prints frames, seconds and fps. DWM composes the swap chain's
// buffers directly (shared surfaces), so this measures the zero-copy path
// without the GDI-redirected staging copy of a legacy blt-model window.
//
// usage: g1-d3d-flipfps.exe out.txt [seconds=10] [flip|blt] [vsync|novsync] [rgba|bgra]
// build: aarch64-w64-mingw32-clang++ -O2 -static tools/g1-d3d-flipfps.cpp -ld3d11 -ldxgi -ld3dcompiler -o g1-d3d-flipfps.exe
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <d3dcompiler.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#define CHECK(x)                                                                 \
    do {                                                                         \
        HRESULT hr_ = (x);                                                       \
        if (FAILED(hr_)) {                                                       \
            std::fprintf(out, "FAIL %s: 0x%08lx\n", #x, (unsigned long)hr_);     \
            std::fclose(out);                                                    \
            return 1;                                                            \
        }                                                                        \
    } while (0)

static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_DESTROY) {
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

static const char kSource[] =
    "cbuffer C : register(b0) { float4 t; };\n"
    "struct V { float4 p : SV_Position; float2 uv : TEXCOORD0; };\n"
    "V VSMain(uint id : SV_VertexID) {\n"
    "  V o; float2 uv = float2((id << 1) & 2, id & 2);\n"
    "  o.p = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1); o.uv = uv; return o; }\n"
    "float4 PSMain(V i) : SV_Target {\n"
    "  float bar = frac(i.uv.x * 8 + t.x);\n"
    "  float3 c = bar < 0.5 ? float3(0.9, 0.3, 0.1) : float3(0.1, 0.4, 0.9);\n"
    "  c *= 0.6 + 0.4 * sin(i.uv.y * 12 + t.x * 6);\n"
    "  return float4(c, 0); }\n";   // alpha 0 on purpose: a present copies colours whatever their alpha

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::printf("usage: %s out.txt [seconds] [flip|blt] [vsync|novsync] [rgba|bgra]\n", argv[0]);
        return 2;
    }
    FILE *out = std::fopen(argv[1], "w");
    if (!out) return 3;
    const double seconds = argc > 2 ? std::atof(argv[2]) : 10.0;
    const bool flip = !(argc > 3 && !std::strcmp(argv[3], "blt"));
    const bool vsync = !(argc > 4 && !std::strcmp(argv[4], "novsync"));
    const bool rgba = argc > 5 && !std::strcmp(argv[5], "rgba");
    const int w = GetSystemMetrics(SM_CXSCREEN), h = GetSystemMetrics(SM_CYSCREEN);

    WNDCLASSW wc = {};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"g1flipfps";
    RegisterClassW(&wc);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"g1-d3d-flipfps", WS_POPUP | WS_VISIBLE, 0, 0, w, h,
                                nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd) {
        std::fprintf(out, "FAIL CreateWindow %lu\n", GetLastError());
        std::fclose(out);
        return 1;
    }

    ID3D11Device *dev = nullptr;
    ID3D11DeviceContext *ctx = nullptr;
    D3D_FEATURE_LEVEL fl = {};
    CHECK(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, &fl,
                            &ctx));
    IDXGIDevice *dxgiDev = nullptr;
    IDXGIAdapter *adapter = nullptr;
    IDXGIFactory2 *factory = nullptr;
    CHECK(dev->QueryInterface(__uuidof(IDXGIDevice), (void **)&dxgiDev));
    CHECK(dxgiDev->GetAdapter(&adapter));
    CHECK(adapter->GetParent(__uuidof(IDXGIFactory2), (void **)&factory));

    DXGI_SWAP_CHAIN_DESC1 scd = {};
    scd.Width = (UINT)w;
    scd.Height = (UINT)h;
    scd.Format = rgba ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM;
    scd.SampleDesc.Count = 1;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.BufferCount = 2;
    scd.SwapEffect = flip ? DXGI_SWAP_EFFECT_FLIP_DISCARD : DXGI_SWAP_EFFECT_DISCARD;
    if (!flip) scd.BufferCount = 1;
    IDXGISwapChain1 *sc = nullptr;
    CHECK(factory->CreateSwapChainForHwnd(dev, hwnd, &scd, nullptr, nullptr, &sc));

    ID3DBlob *vsCode = nullptr, *psCode = nullptr;
    CHECK(D3DCompile(kSource, sizeof(kSource) - 1, nullptr, nullptr, nullptr, "VSMain", "vs_4_0", 0, 0, &vsCode, nullptr));
    CHECK(D3DCompile(kSource, sizeof(kSource) - 1, nullptr, nullptr, nullptr, "PSMain", "ps_4_0", 0, 0, &psCode, nullptr));
    ID3D11VertexShader *vs = nullptr;
    ID3D11PixelShader *ps = nullptr;
    CHECK(dev->CreateVertexShader(vsCode->GetBufferPointer(), vsCode->GetBufferSize(), nullptr, &vs));
    CHECK(dev->CreatePixelShader(psCode->GetBufferPointer(), psCode->GetBufferSize(), nullptr, &ps));
    D3D11_BUFFER_DESC cbd = {};
    cbd.ByteWidth = 16;
    cbd.Usage = D3D11_USAGE_DYNAMIC;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    ID3D11Buffer *cb = nullptr;
    CHECK(dev->CreateBuffer(&cbd, nullptr, &cb));

    LARGE_INTEGER freq, t0, now;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);
    long frames = 0;
    double elapsed = 0.0, worst = 0.0, last = 0.0;
    MSG msg;
    while (elapsed < seconds) {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        ID3D11Texture2D *bb = nullptr;
        CHECK(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void **)&bb));
        ID3D11RenderTargetView *rtv = nullptr;
        CHECK(dev->CreateRenderTargetView(bb, nullptr, &rtv));
        D3D11_MAPPED_SUBRESOURCE m;
        CHECK(ctx->Map(cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m));
        float t[4] = {(float)elapsed, 0, 0, 0};
        std::memcpy(m.pData, t, sizeof(t));
        ctx->Unmap(cb, 0);
        D3D11_VIEWPORT vp = {0, 0, (float)w, (float)h, 0, 1};
        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        ctx->RSSetViewports(1, &vp);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(vs, nullptr, 0);
        ctx->PSSetShader(ps, nullptr, 0);
        ctx->PSSetConstantBuffers(0, 1, &cb);
        ctx->Draw(3, 0);
        CHECK(sc->Present(vsync ? 1 : 0, 0));
        rtv->Release();
        bb->Release();
        ++frames;
        QueryPerformanceCounter(&now);
        elapsed = (double)(now.QuadPart - t0.QuadPart) / (double)freq.QuadPart;
        if (frames > 5 && elapsed - last > worst) worst = elapsed - last;
        last = elapsed;
    }
    std::fprintf(out, "%s %s %s %dx%d fl=0x%x: %ld frames in %.2f s = %.1f fps, worst frame %.1f ms\n",
                 flip ? "flip" : "blt", vsync ? "vsync" : "novsync", rgba ? "rgba" : "bgra", w, h, (unsigned)fl,
                 frames, elapsed, frames / elapsed, worst * 1000.0);
    std::fclose(out);
    sc->Release();
    DestroyWindow(hwnd);
    return 0;
}
