/* SPDX-License-Identifier: GPL-2.0-or-later */
// Headless Direct2D text/geometry test: renders large text and filled paths
// into an offscreen BGRA texture on the PowerVR adapter ("hw") or on WARP
// ("warp"), reads it back and writes a BMP. Comparing the two isolates
// driver-side geometry corruption (seen in DWM / LogonUI) from D2D itself.
//
// usage: g1-d2d-text.exe hw|warp out.bmp [frames] [text] [size] [only|text|ell|all] [font] [cleartype]
//   font: DirectWrite family of the big text (default "Segoe UI"); "\uXXXX" escapes in text.
//   cleartype: 1 = ClearType text antialiasing (DWM title bars), default grayscale.
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <d2d1_1.h>
#include <dwrite.h>
#include <cstdio>
#include <cstdlib>
#include <cwchar>

static const UINT W = 1024, H = 512;
wchar_t g_text[64] = L"22:44 0123";
static float g_size = 160.0f;
static bool g_only = false, g_noText = false, g_noShapes = false;

#define CHECK(expr) do { HRESULT hr_ = (expr); if (FAILED(hr_)) { \
    std::printf("FAIL %s = 0x%08lx (line %d)\n", #expr, (unsigned long)hr_, __LINE__); return 1; } } while (0)

static IDXGIAdapter *findAdapter(const wchar_t *needle)
{
    IDXGIFactory1 *factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void **)&factory))) return nullptr;
    IDXGIAdapter1 *adapter = nullptr, *found = nullptr;
    for (UINT i = 0; factory->EnumAdapters1(i, &adapter) == S_OK; ++i) {
        DXGI_ADAPTER_DESC1 desc;
        adapter->GetDesc1(&desc);
        std::wprintf(L"adapter %u: %ls\n", i, desc.Description);
        if (!found && wcsstr(desc.Description, needle)) found = adapter;
        else adapter->Release();
    }
    factory->Release();
    return found;
}

static bool writeBmp(const char *path, const BYTE *pixels, UINT pitch)
{
    FILE *f = std::fopen(path, "wb");
    if (!f) return false;
    BITMAPFILEHEADER fh{};
    BITMAPINFOHEADER ih{};
    fh.bfType = 0x4d42;
    fh.bfOffBits = sizeof(fh) + sizeof(ih);
    fh.bfSize = fh.bfOffBits + W * H * 4;
    ih.biSize = sizeof(ih);
    ih.biWidth = W;
    ih.biHeight = -(LONG)H;
    ih.biPlanes = 1;
    ih.biBitCount = 32;
    std::fwrite(&fh, sizeof(fh), 1, f);
    std::fwrite(&ih, sizeof(ih), 1, f);
    for (UINT y = 0; y < H; ++y) std::fwrite(pixels + y * pitch, W * 4, 1, f);
    std::fclose(f);
    return true;
}

static void drawScene(ID2D1DeviceContext *dc, ID2D1Factory1 *factory, IDWriteTextFormat *big,
                      IDWriteTextFormat *small, ID2D1SolidColorBrush *white, UINT frame)
{
    dc->BeginDraw();
    dc->Clear(D2D1::ColorF(0.0f, 0.1f, 0.75f, 1.0f));
    const wchar_t *clock = g_text;
    dc->DrawText(clock, (UINT32)wcslen(clock), big, D2D1::RectF(10, 0, (FLOAT)W, 220), white);
    const wchar_t line[] = L"Device Manager - Task Manager 0123456789 abcdefghijklmnopqrstuvwxyz";
    for (UINT i = 0; i < ((g_only || g_noText) ? 0u : 6u); ++i)
        dc->DrawText(line, (UINT32)wcslen(line), small, D2D1::RectF(10, 230.0f + i * 22.0f, (FLOAT)W, 260.0f + i * 22.0f), white);
    // Anti-aliased filled geometry: an ellipse row and a star path.
    for (UINT i = 0; i < ((g_only || g_noShapes) ? 0u : 8u); ++i)
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(60.0f + i * 70.0f, 420.0f), 28.0f, 40.0f), white);
    ID2D1PathGeometry *star = nullptr;
    if (!g_only && !g_noShapes)
    if (SUCCEEDED(factory->CreatePathGeometry(&star))) {
        ID2D1GeometrySink *sink = nullptr;
        if (SUCCEEDED(star->Open(&sink))) {
            const float cx = 900, cy = 400;
            sink->BeginFigure(D2D1::Point2F(cx, cy - 90), D2D1_FIGURE_BEGIN_FILLED);
            for (int k = 1; k < 10; ++k) {
                const float r = (k & 1) ? 35.0f : 90.0f;
                const float a = 3.14159265f * k / 5.0f;
                sink->AddLine(D2D1::Point2F(cx + r * std::sin(a), cy - r * std::cos(a)));
            }
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            sink->Close();
            sink->Release();
            dc->FillGeometry(star, white);
        }
        star->Release();
    }
    (void)frame;
    dc->EndDraw();
}

int main(int argc, char **argv)
{
    if (argc < 3) { std::printf("usage: %s hw|warp out.bmp [frames]\n", argv[0]); return 2; }
    const bool warp = !std::strcmp(argv[1], "warp");
    const UINT frames = argc > 3 ? (UINT)std::atoi(argv[3]) : 3u;
    if (argc > 4) MultiByteToWideChar(CP_UTF8, 0, argv[4], -1, g_text, 64);
    if (argc > 5) g_size = (float)std::atof(argv[5]);
    if (argc > 6) {
        g_only = !std::strcmp(argv[6], "only");
        g_noShapes = !std::strcmp(argv[6], "text");
        g_noText = !std::strcmp(argv[6], "ell");
    }
    WCHAR font[64] = L"Segoe UI";
    if (argc > 7) MultiByteToWideChar(CP_UTF8, 0, argv[7], -1, font, 64);
    const bool clearType = argc > 8 && std::atoi(argv[8]) != 0;
    /* "\uXXXX" escapes, for icon-font code points the shell cannot pass. */
    {
        WCHAR out[64];
        int o = 0;
        for (int i = 0; g_text[i] && o < 63; ++i) {
            if (g_text[i] == L'\\' && g_text[i + 1] == L'u' && g_text[i + 2] && g_text[i + 3] &&
                g_text[i + 4] && g_text[i + 5]) {
                WCHAR hex[5] = {g_text[i + 2], g_text[i + 3], g_text[i + 4], g_text[i + 5], 0};
                out[o++] = (WCHAR)wcstoul(hex, nullptr, 16);
                i += 5;
            } else {
                out[o++] = g_text[i];
            }
        }
        out[o] = 0;
        wcscpy(g_text, out);
    }
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    IDXGIAdapter *adapter = warp ? nullptr : findAdapter(L"Allwinner");
    if (!warp && !adapter) { std::printf("FAIL no Allwinner adapter\n"); return 1; }
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
    ID3D11Device *dev = nullptr;
    ID3D11DeviceContext *ctx = nullptr;
    D3D_FEATURE_LEVEL got{};
    CHECK(D3D11CreateDevice(adapter, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                            D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 2, D3D11_SDK_VERSION, &dev, &got, &ctx));
    std::printf("device %s fl=0x%x\n", warp ? "warp" : "hw", (unsigned)got);

    D3D11_TEXTURE2D_DESC td{};
    td.Width = W; td.Height = H; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    ID3D11Texture2D *target = nullptr;
    CHECK(dev->CreateTexture2D(&td, nullptr, &target));
    td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D *staging = nullptr;
    CHECK(dev->CreateTexture2D(&td, nullptr, &staging));

    ID2D1Factory1 *factory = nullptr;
    CHECK(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), nullptr, (void **)&factory));
    IDXGIDevice *dxgiDev = nullptr;
    CHECK(dev->QueryInterface(__uuidof(IDXGIDevice), (void **)&dxgiDev));
    ID2D1Device *d2dDev = nullptr;
    CHECK(factory->CreateDevice(dxgiDev, &d2dDev));
    ID2D1DeviceContext *dc = nullptr;
    CHECK(d2dDev->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &dc));
    IDXGISurface *surface = nullptr;
    CHECK(target->QueryInterface(__uuidof(IDXGISurface), (void **)&surface));
    D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    ID2D1Bitmap1 *bitmap = nullptr;
    CHECK(dc->CreateBitmapFromDxgiSurface(surface, &bp, &bitmap));
    dc->SetTarget(bitmap);
    dc->SetTextAntialiasMode(clearType ? D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE : D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);

    IDWriteFactory *dw = nullptr;
    CHECK(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), (IUnknown **)&dw));
    IDWriteTextFormat *big = nullptr, *small = nullptr;
    CHECK(dw->CreateTextFormat(font, nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL,
                               DWRITE_FONT_STRETCH_NORMAL, g_size, L"en-us", &big));
    CHECK(dw->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                               DWRITE_FONT_STRETCH_NORMAL, 16.0f, L"en-us", &small));
    ID2D1SolidColorBrush *white = nullptr;
    CHECK(dc->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &white));

    for (UINT f = 0; f < frames; ++f) drawScene(dc, factory, big, small, white, f);

    ctx->CopyResource(staging, target);
    D3D11_MAPPED_SUBRESOURCE map{};
    CHECK(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &map));
    const BYTE *px = (const BYTE *)map.pData;
    unsigned long long sum = 0;
    for (UINT y = 0; y < H; ++y)
        for (UINT x = 0; x < W * 4; ++x) sum = sum * 131 + px[y * map.RowPitch + x];
    const bool ok = writeBmp(argv[2], px, map.RowPitch);
    ctx->Unmap(staging, 0);
    std::printf("frames=%u hash=%016llx bmp=%s\n", frames, sum, ok ? "ok" : "FAILED");
    return ok ? 0 : 1;
}
