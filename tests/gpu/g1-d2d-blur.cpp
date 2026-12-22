/* SPDX-License-Identifier: GPL-2.0-or-later */
// Headless Direct2D blur/shadow test: a white rectangle goes through the
// Gaussian blur or the shadow effect and is drawn over a light background,
// on the PowerVR adapter ("hw") or on WARP ("warp"). Prints the horizontal
// profile of the middle row and the vertical profile of the middle column
// (the two passes of D2D's separable blur), writes a BMP and a hash.
// Popup and window shadows composed by DWM showed hard left/right edges with
// a soft vertical falloff on the A7Z (2026-12-11).
//
// usage: g1-d2d-blur.exe hw|warp out.bmp [blur|shadow|hblur|vblur|none] [stddev] [speed|balanced|quality] [soft|hard] [f16|f32|-] [frames] [hook]
#include <windows.h>
#include <initguid.h>
#include <d3d11.h>
#include <d3d11_1.h>
#include <dxgi.h>
#include <d2d1_1.h>
#include <d2d1effects.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>

static const UINT W = 512, H = 256;

#define CHECK(expr) do { HRESULT hr_ = (expr); if (FAILED(hr_)) { \
    std::printf("FAIL %s = 0x%08lx (line %d)\n", #expr, (unsigned long)hr_, __LINE__); return 1; } } while (0)

//
// "hook" (argv[9]): patch the immediate context's Draw* vtable entries and
// print the API-level state Direct2D has bound at each draw, to compare
// with a hand-written replay of the same pass.
//
typedef void (STDMETHODCALLTYPE *DrawFn)(ID3D11DeviceContext *, UINT, UINT);
typedef void (STDMETHODCALLTYPE *DrawIndexedFn)(ID3D11DeviceContext *, UINT, UINT, INT);
typedef void (STDMETHODCALLTYPE *DrawInstancedFn)(ID3D11DeviceContext *, UINT, UINT, UINT, UINT);
static DrawFn g_draw;
static DrawIndexedFn g_drawIndexed;
static DrawInstancedFn g_drawInstanced;
static int g_drawNo;

static void printTexture(const char *tag, ID3D11Resource *res)
{
    ID3D11Texture2D *t = nullptr;
    if (!res || FAILED(res->QueryInterface(__uuidof(ID3D11Texture2D), (void **)&t))) {
        std::printf("  %s: not a 2D texture\n", tag);
        return;
    }
    D3D11_TEXTURE2D_DESC d;
    t->GetDesc(&d);
    std::printf("  %s: tex %p %ux%u mips=%u array=%u fmt=%u samples=%u usage=%u bind=0x%x cpu=0x%x misc=0x%x\n", tag, (void *)t,
                d.Width, d.Height, d.MipLevels, d.ArraySize, d.Format, d.SampleDesc.Count, d.Usage, d.BindFlags,
                d.CPUAccessFlags, d.MiscFlags);
    t->Release();
}

static void dumpState(ID3D11DeviceContext *c, const char *what, UINT count)
{
    std::printf("== %s #%d count=%u\n", what, g_drawNo++, count);
    D3D11_VIEWPORT vp[2];
    UINT n = 2;
    c->RSGetViewports(&n, vp);
    for (UINT i = 0; i < n; ++i)
        std::printf("  vp%u %.1f,%.1f %.1fx%.1f depth %.3f..%.3f\n", i, vp[i].TopLeftX, vp[i].TopLeftY, vp[i].Width, vp[i].Height,
                    vp[i].MinDepth, vp[i].MaxDepth);
    D3D11_RECT sc[2];
    n = 2;
    c->RSGetScissorRects(&n, sc);
    for (UINT i = 0; i < n; ++i)
        std::printf("  scissor%u %ld,%ld-%ld,%ld\n", i, sc[i].left, sc[i].top, sc[i].right, sc[i].bottom);
    ID3D11RasterizerState *rs = nullptr;
    c->RSGetState(&rs);
    if (rs) {
        D3D11_RASTERIZER_DESC d;
        rs->GetDesc(&d);
        std::printf("  rs fill=%u cull=%u ccw=%d bias=%d,%.3f,%.3f clip=%d scissor=%d ms=%d aa=%d\n", d.FillMode, d.CullMode,
                    d.FrontCounterClockwise, d.DepthBias, d.DepthBiasClamp, d.SlopeScaledDepthBias, d.DepthClipEnable,
                    d.ScissorEnable, d.MultisampleEnable, d.AntialiasedLineEnable);
        rs->Release();
    } else {
        std::printf("  rs default\n");
    }
    ID3D11BlendState *bs = nullptr;
    FLOAT bf[4];
    UINT mask = 0;
    c->OMGetBlendState(&bs, bf, &mask);
    if (bs) {
        D3D11_BLEND_DESC d;
        bs->GetDesc(&d);
        std::printf("  blend a2c=%d indep=%d rt0 en=%d %u,%u,%u %u,%u,%u mask=0x%x factor=%.2f,%.2f,%.2f,%.2f samplemask=0x%x\n",
                    d.AlphaToCoverageEnable, d.IndependentBlendEnable, d.RenderTarget[0].BlendEnable, d.RenderTarget[0].SrcBlend,
                    d.RenderTarget[0].DestBlend, d.RenderTarget[0].BlendOp, d.RenderTarget[0].SrcBlendAlpha,
                    d.RenderTarget[0].DestBlendAlpha, d.RenderTarget[0].BlendOpAlpha, d.RenderTarget[0].RenderTargetWriteMask,
                    bf[0], bf[1], bf[2], bf[3], mask);
        bs->Release();
    } else {
        std::printf("  blend default samplemask=0x%x\n", mask);
    }
    ID3D11DepthStencilState *ds = nullptr;
    UINT ref = 0;
    c->OMGetDepthStencilState(&ds, &ref);
    if (ds) {
        D3D11_DEPTH_STENCIL_DESC d;
        ds->GetDesc(&d);
        std::printf("  dss depth=%d write=%u func=%u stencil=%d ref=%u\n", d.DepthEnable, d.DepthWriteMask, d.DepthFunc,
                    d.StencilEnable, ref);
        ds->Release();
    } else {
        std::printf("  dss default ref=%u\n", ref);
    }
    ID3D11RenderTargetView *rtv[2] = {};
    ID3D11DepthStencilView *dsv = nullptr;
    c->OMGetRenderTargets(2, rtv, &dsv);
    for (UINT i = 0; i < 2; ++i) {
        if (!rtv[i])
            continue;
        D3D11_RENDER_TARGET_VIEW_DESC d;
        rtv[i]->GetDesc(&d);
        std::printf("  rtv%u fmt=%u dim=%u mip=%u\n", i, d.Format, d.ViewDimension, d.Texture2D.MipSlice);
        ID3D11Resource *r = nullptr;
        rtv[i]->GetResource(&r);
        printTexture("rt", r);
        if (r) r->Release();
        rtv[i]->Release();
    }
    std::printf("  dsv %p\n", (void *)dsv);
    if (dsv) dsv->Release();
    ID3D11ShaderResourceView *srv[4] = {};
    c->PSGetShaderResources(0, 4, srv);
    for (UINT i = 0; i < 4; ++i) {
        if (!srv[i])
            continue;
        D3D11_SHADER_RESOURCE_VIEW_DESC d;
        srv[i]->GetDesc(&d);
        std::printf("  srv%u fmt=%u dim=%u mips=%u..+%u\n", i, d.Format, d.ViewDimension, d.Texture2D.MostDetailedMip, d.Texture2D.MipLevels);
        ID3D11Resource *r = nullptr;
        srv[i]->GetResource(&r);
        printTexture("srv res", r);
        if (r) r->Release();
        srv[i]->Release();
    }
    ID3D11SamplerState *smp[4] = {};
    c->PSGetSamplers(0, 4, smp);
    for (UINT i = 0; i < 4; ++i) {
        if (!smp[i])
            continue;
        D3D11_SAMPLER_DESC d;
        smp[i]->GetDesc(&d);
        std::printf("  smp%u filter=0x%x addr=%u,%u,%u bias=%.2f aniso=%u cmp=%u lod=%.2f..%.2f border=%.2f,%.2f,%.2f,%.2f\n", i,
                    d.Filter, d.AddressU, d.AddressV, d.AddressW, d.MipLODBias, d.MaxAnisotropy, d.ComparisonFunc, d.MinLOD,
                    d.MaxLOD, d.BorderColor[0], d.BorderColor[1], d.BorderColor[2], d.BorderColor[3]);
        smp[i]->Release();
    }
    ID3D11DeviceContext1 *c1 = nullptr;
    if (SUCCEEDED(c->QueryInterface(__uuidof(ID3D11DeviceContext1), (void **)&c1))) {
        for (int stage = 0; stage < 2; ++stage) {
            ID3D11Buffer *cb[2] = {};
            UINT first[2] = {}, num[2] = {};
            if (stage == 0) c1->VSGetConstantBuffers1(0, 2, cb, first, num);
            else c1->PSGetConstantBuffers1(0, 2, cb, first, num);
            for (UINT i = 0; i < 2; ++i) {
                if (!cb[i])
                    continue;
                D3D11_BUFFER_DESC d;
                cb[i]->GetDesc(&d);
                std::printf("  %scb%u %p bytes=%u usage=%u cpu=0x%x first=%u num=%u\n", stage ? "ps" : "vs", i, (void *)cb[i],
                            d.ByteWidth, d.Usage, d.CPUAccessFlags, first[i], num[i]);
                cb[i]->Release();
            }
        }
        c1->Release();
    }
    ID3D11Buffer *vb = nullptr;
    UINT stride = 0, off = 0;
    c->IAGetVertexBuffers(0, 1, &vb, &stride, &off);
    if (vb) {
        D3D11_BUFFER_DESC d;
        vb->GetDesc(&d);
        std::printf("  vb0 %p bytes=%u usage=%u stride=%u offset=%u\n", (void *)vb, d.ByteWidth, d.Usage, stride, off);
        vb->Release();
    }
    D3D11_PRIMITIVE_TOPOLOGY topo;
    c->IAGetPrimitiveTopology(&topo);
    std::printf("  topology=%u\n", topo);
}

static void STDMETHODCALLTYPE hookDraw(ID3D11DeviceContext *c, UINT count, UINT start)
{
    dumpState(c, "Draw", count);
    g_draw(c, count, start);
}

static void STDMETHODCALLTYPE hookDrawIndexed(ID3D11DeviceContext *c, UINT count, UINT start, INT base)
{
    dumpState(c, "DrawIndexed", count);
    g_drawIndexed(c, count, start, base);
}

static void STDMETHODCALLTYPE hookDrawInstanced(ID3D11DeviceContext *c, UINT count, UINT inst, UINT start, UINT startInst)
{
    dumpState(c, "DrawInstanced", count);
    g_drawInstanced(c, count, inst, start, startInst);
}

static void installDrawHooks(ID3D11DeviceContext *c)
{
    void **vt = *(void ***)c;
    DWORD old = 0;
    // ID3D11DeviceContext vtable: 12 DrawIndexed, 13 Draw, 21 DrawInstanced.
    VirtualProtect(&vt[12], sizeof(void *) * 10, PAGE_READWRITE, &old);
    g_drawIndexed = (DrawIndexedFn)vt[12];
    g_draw = (DrawFn)vt[13];
    g_drawInstanced = (DrawInstancedFn)vt[21];
    vt[12] = (void *)hookDrawIndexed;
    vt[13] = (void *)hookDraw;
    vt[21] = (void *)hookDrawInstanced;
    VirtualProtect(&vt[12], sizeof(void *) * 10, old, &old);
    std::printf("draw hooks installed\n");
}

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

int main(int argc, char **argv)
{
    if (argc < 3) { std::printf("usage: %s hw|warp out.bmp [blur|shadow|hblur|vblur|none] [stddev]\n", argv[0]); return 2; }
    const bool warp = !std::strcmp(argv[1], "warp");
    const char *mode = argc > 3 ? argv[3] : "blur";
    const float stddev = argc > 4 ? (float)std::atof(argv[4]) : 8.0f;
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    IDXGIAdapter *adapter = warp ? nullptr : findAdapter(L"Allwinner");
    if (!warp && !adapter) { std::printf("FAIL no Allwinner adapter\n"); return 1; }
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
    ID3D11Device *dev = nullptr;
    ID3D11DeviceContext *ctx = nullptr;
    D3D_FEATURE_LEVEL got{};
    CHECK(D3D11CreateDevice(adapter, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                            D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 2, D3D11_SDK_VERSION, &dev, &got, &ctx));
    std::printf("device %s fl=0x%x mode=%s stddev=%.1f\n", warp ? "warp" : "hw", (unsigned)got, mode, stddev);
    if (argc > 9 && !std::strcmp(argv[9], "hook")) installDrawHooks(ctx);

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
    const D2D1_PIXEL_FORMAT pf = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
    D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW, pf);
    ID2D1Bitmap1 *bitmap = nullptr;
    CHECK(dc->CreateBitmapFromDxgiSurface(surface, &bp, &bitmap));
    // argv[7] "f16": effect intermediates in 16-bit float (D2D1_BUFFER_PRECISION_16BPC_FLOAT)
    // instead of 8-bit BGRA; "f32" likewise 32-bit float.
    if (argc > 7 && (!std::strcmp(argv[7], "f16") || !std::strcmp(argv[7], "f32"))) {
        D2D1_RENDERING_CONTROLS rc = {};
        dc->GetRenderingControls(&rc);
        rc.bufferPrecision = !std::strcmp(argv[7], "f16") ? D2D1_BUFFER_PRECISION_16BPC_FLOAT : D2D1_BUFFER_PRECISION_32BPC_FLOAT;
        dc->SetRenderingControls(&rc);
        std::printf("intermediates %s\n", argv[7]);
    }

    // Source: an opaque dark rectangle on transparent, in its own bitmap.
    ID2D1Bitmap1 *src = nullptr;
    CHECK(dc->CreateBitmap(D2D1::SizeU(W, H), nullptr, 0, D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET, pf), &src));
    ID2D1SolidColorBrush *ink = nullptr;
    CHECK(dc->CreateSolidColorBrush(D2D1::ColorF(0.1f, 0.2f, 0.4f, 1.0f), &ink));
    dc->SetTarget(src);
    dc->BeginDraw();
    dc->Clear(D2D1::ColorF(0, 0, 0, 0));
    dc->FillRectangle(D2D1::RectF(160, 80, 352, 176), ink);
    CHECK(dc->EndDraw());

    ID2D1Effect *fx = nullptr;
    if (!std::strcmp(mode, "blur")) {
        CHECK(dc->CreateEffect(CLSID_D2D1GaussianBlur, &fx));
        fx->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, stddev);
        // argv[5]: speed|balanced|quality (quality: no downscaling); argv[6]: soft|hard border.
        if (argc > 5) {
            // D2D1_GAUSSIANBLUR_OPTIMIZATION (not in the mingw headers): 0 speed, 1 balanced, 2 quality.
            const UINT32 o = !std::strcmp(argv[5], "speed") ? 0u : !std::strcmp(argv[5], "quality") ? 2u : 1u;
            fx->SetValue(D2D1_GAUSSIANBLUR_PROP_OPTIMIZATION, o);
        }
        if (argc > 6)
            fx->SetValue(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE,
                         !std::strcmp(argv[6], "hard") ? D2D1_BORDER_MODE_HARD : D2D1_BORDER_MODE_SOFT);
    } else if (!std::strcmp(mode, "shadow")) {
        CHECK(dc->CreateEffect(CLSID_D2D1Shadow, &fx));
        fx->SetValue(D2D1_SHADOW_PROP_BLUR_STANDARD_DEVIATION, stddev);
    } else if (!std::strcmp(mode, "hblur") || !std::strcmp(mode, "vblur")) {
        // One direction only: 0 degrees blurs along x, 90 along y.
        CHECK(dc->CreateEffect(CLSID_D2D1DirectionalBlur, &fx));
        fx->SetValue(D2D1_DIRECTIONALBLUR_PROP_STANDARD_DEVIATION, stddev);
        fx->SetValue(D2D1_DIRECTIONALBLUR_PROP_ANGLE, !std::strcmp(mode, "hblur") ? 0.0f : 90.0f);
    }
    if (fx) fx->SetInput(0, src);

    // argv[8]: frames, the whole effect drawn again each frame (default 1);
    // the readback shows the last one.
    const int frames = argc > 8 ? std::atoi(argv[8]) : 1;
    dc->SetTarget(bitmap);
    for (int f = 0; f < (frames > 0 ? frames : 1); ++f) {
        dc->BeginDraw();
        dc->Clear(D2D1::ColorF(0.95f, 0.95f, 0.95f, 1.0f));
        if (fx) dc->DrawImage(fx);
        else dc->DrawBitmap(src);
        CHECK(dc->EndDraw());
    }

    ctx->CopyResource(staging, target);
    D3D11_MAPPED_SUBRESOURCE map{};
    CHECK(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &map));
    const BYTE *px = (const BYTE *)map.pData;
    unsigned long long sum = 0;
    for (UINT y = 0; y < H; ++y)
        for (UINT x = 0; x < W * 4; ++x) sum = sum * 131 + px[y * map.RowPitch + x];
    // Green channel profiles every 4 px: row H/2 from x=120..392, column W/2 from y=40..216.
    std::printf("row y=%u:", H / 2);
    for (UINT x = 120; x <= 392; x += 4) std::printf(" %u", px[(H / 2) * map.RowPitch + x * 4 + 1]);
    std::printf("\ncol x=%u:", W / 2);
    for (UINT y = 40; y <= 216; y += 4) std::printf(" %u", px[y * map.RowPitch + (W / 2) * 4 + 1]);
    std::printf("\n");
    const bool ok = writeBmp(argv[2], px, map.RowPitch);
    ctx->Unmap(staging, 0);
    std::printf("hash=%016llx bmp=%s\n", sum, ok ? "ok" : "FAILED");
    return ok ? 0 : 1;
}
