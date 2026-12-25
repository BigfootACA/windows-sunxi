/* SPDX-License-Identifier: GPL-2.0-or-later */
// Headless D3D11 check of copies out of and into render targets on the sunxi
// GPU or WARP. The driver does them on the GPU without waiting (transfer job or
// draw); every copy is followed by work that must not overtake it.
//
// A source of W x H is drawn with a pattern that names every pixel and changes
// with every round. It is copied whole and in rectangles (odd edges, moved,
// into a target of another size, one texel, one row, one column) into targets
// that were cleared or drawn before; then the source is drawn over at once. The
// targets are read back and every texel is compared, inside and outside the
// rectangle. Formats: R8G8B8A8, B8G8R8A8, their sRGB versions. The last part
// updates constants the way ANGLE does (staging buffer, MAP_WRITE, copy, draw).
//
// usage: g1-d3d-copyrt.exe hw|warp [rounds]
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>

static const char kHlsl[] =
    "cbuffer C : register(b0) { uint4 c; };\n"
    "float4 vs(uint id : SV_VertexID) : SV_Position { return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0, 1); }\n"
    "float4 ps(float4 p : SV_Position) : SV_Target { uint x = (uint)p.x, y = (uint)p.y;\n"
    "  return float4(uint4(x & 255, y & 255, ((x >> 8) | ((y >> 8) << 4)) & 255, (c.x + x * 3 + y * 7) & 255)) / 255.0; }\n";

static unsigned pattern(unsigned x, unsigned y, unsigned k)
{
    return (x & 255) | (y & 255) << 8 | (((x >> 8) | ((y >> 8) << 4)) & 255) << 16 | ((k + x * 3 + y * 7) & 255) << 24;
}

static IDXGIAdapter *findAdapter()
{
    IDXGIFactory1 *factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void **)&factory))) return nullptr;
    IDXGIAdapter1 *adapter = nullptr, *found = nullptr;
    for (UINT i = 0; factory->EnumAdapters1(i, &adapter) == S_OK; ++i) {
        DXGI_ADAPTER_DESC1 desc;
        adapter->GetDesc1(&desc);
        if (!found && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && desc.VendorId != 0x1414) found = adapter;
        else adapter->Release();
    }
    factory->Release();
    return found;
}

static ID3D11Device *dev;
static ID3D11DeviceContext *ctx;
static ID3D11VertexShader *vs;
static ID3D11PixelShader *ps;
static ID3D11Buffer *cb, *stagingCb;

struct Target { ID3D11Texture2D *tex; ID3D11RenderTargetView *rtv; UINT w, h; };

static bool makeTarget(Target *t, UINT w, UINT h, DXGI_FORMAT typeless, DXGI_FORMAT view, UINT misc)
{
    D3D11_TEXTURE2D_DESC d = {};
    d.Width = w; d.Height = h; d.MipLevels = d.ArraySize = 1; d.Format = typeless; d.SampleDesc.Count = 1;
    d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE; d.MiscFlags = misc;
    D3D11_RENDER_TARGET_VIEW_DESC v = {};
    v.Format = view; v.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    t->w = w; t->h = h; t->tex = nullptr; t->rtv = nullptr;
    return SUCCEEDED(dev->CreateTexture2D(&d, nullptr, &t->tex)) && SUCCEEDED(dev->CreateRenderTargetView(t->tex, &v, &t->rtv));
}

static void drop(Target *t) { if (t->rtv) t->rtv->Release(); if (t->tex) t->tex->Release(); }

// The way ANGLE updates constants.
static bool constants(unsigned k)
{
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ctx->Map(stagingCb, 0, D3D11_MAP_WRITE, 0, &m))) return false;
    unsigned v[4] = {k, 0, 0, 0};
    std::memcpy(m.pData, v, sizeof v);
    ctx->Unmap(stagingCb, 0);
    const D3D11_BOX b = {0, 0, 0, 16, 1, 1};
    ctx->CopySubresourceRegion(cb, 0, 0, 0, 0, stagingCb, 0, &b);
    return true;
}

static void draw(const Target &t, unsigned k)
{
    constants(k);
    const D3D11_VIEWPORT vp = {0, 0, (float)t.w, (float)t.h, 0, 1};
    ctx->RSSetViewports(1, &vp);
    ctx->OMSetRenderTargets(1, &t.rtv, nullptr);
    ctx->Draw(3, 0);
    ID3D11RenderTargetView *none = nullptr;
    ctx->OMSetRenderTargets(1, &none, nullptr);
}

static const float kClear[4] = {0, 0, 0, 0};

int main(int argc, char **argv)
{
    const bool warp = argc > 1 && !std::strcmp(argv[1], "warp");
    const unsigned rounds = argc > 2 ? (unsigned)std::atoi(argv[2]) : 6;
    IDXGIAdapter *adapter = warp ? nullptr : findAdapter();
    if (!warp && !adapter) { std::printf("FAIL no hardware adapter\n"); return 1; }
    const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    if (FAILED(D3D11CreateDevice(adapter, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, &level, 1,
                                 D3D11_SDK_VERSION, &dev, nullptr, &ctx))) { std::printf("FAIL device\n"); return 1; }
    // The pattern is written as UNORM values that are exact bytes.
    ID3DBlob *b1 = nullptr, *b2 = nullptr, *err = nullptr;
    if (FAILED(D3DCompile(kHlsl, sizeof kHlsl - 1, "c", nullptr, nullptr, "vs", "vs_5_0", 0, 0, &b1, &err)) ||
        FAILED(D3DCompile(kHlsl, sizeof kHlsl - 1, "c", nullptr, nullptr, "ps", "ps_5_0", 0, 0, &b2, &err)) ||
        FAILED(dev->CreateVertexShader(b1->GetBufferPointer(), b1->GetBufferSize(), nullptr, &vs)) ||
        FAILED(dev->CreatePixelShader(b2->GetBufferPointer(), b2->GetBufferSize(), nullptr, &ps))) {
        std::printf("FAIL shader %s\n", err ? (const char *)err->GetBufferPointer() : "");
        return 1;
    }
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = 16; bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    dev->CreateBuffer(&bd, nullptr, &cb);
    bd.BindFlags = 0; bd.Usage = D3D11_USAGE_STAGING; bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    dev->CreateBuffer(&bd, nullptr, &stagingCb);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(vs, nullptr, 0);
    ctx->PSSetShader(ps, nullptr, 0);
    ctx->PSSetConstantBuffers(0, 1, &cb);

    const UINT W = 645, H = 363;
    struct Copy { UINT dw, dh, x, y, w, h, dx, dy; } copies[] = {
        {W, H, 0, 0, W, H, 0, 0},       {W, H, 0, 0, W, H, 0, 0},         // the first: CopyResource
        {W, H, 13, 7, 301, 45, 13, 7},  {W, H, 0, 100, W, 4, 0, 100},
        {W, H, 100, 0, 1, H, 100, 0},   {W, H, 77, 55, 1, 1, 77, 55},
        {W, H, 5, 9, 400, 200, 33, 70}, {W, H, 200, 150, 300, 200, 11, 3},
        {800, 500, 0, 0, W, H, 97, 51}, {256, 128, 301, 203, 200, 99, 31, 17},
        {64, 64, 600, 300, 45, 63, 0, 0},
    };
    struct Format { const char *name; DXGI_FORMAT res, view; bool bgr; } formats[] = {
        {"R8G8B8A8", DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, false},
        {"B8G8R8A8", DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM, true},
        {"R8G8B8A8 sRGB", DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_UNORM, false},
        {"B8G8R8A8 sRGB", DXGI_FORMAT_B8G8R8A8_TYPELESS, DXGI_FORMAT_B8G8R8A8_UNORM, true},
    };
    unsigned failed = 0, checks = 0;
    for (const Format &f : formats)
    for (UINT shared = 0; shared < 2; ++shared) {
        for (unsigned c = 0; c < ARRAYSIZE(copies); ++c) {
            const Copy &k = copies[c];
            Target s, d;
            const UINT misc = shared ? D3D11_RESOURCE_MISC_SHARED : 0;
            if (!makeTarget(&s, W, H, f.res, f.view, 0) || !makeTarget(&d, k.dw, k.dh, f.res, f.view, misc)) {
                std::printf("FAIL %s: targets\n", f.name);
                ++failed;
                continue;
            }
            D3D11_TEXTURE2D_DESC sd = {};
            d.tex->GetDesc(&sd);
            sd.BindFlags = sd.MiscFlags = 0; sd.Usage = D3D11_USAGE_STAGING; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            ID3D11Texture2D *back = nullptr;
            dev->CreateTexture2D(&sd, nullptr, &back);
            for (unsigned r = 0; r < rounds; ++r) {
                const bool cleared = r & 1;
                const unsigned key = 1 + r * 31 + c * 5, other = key + 101;
                draw(s, key);
                if (cleared) ctx->ClearRenderTargetView(d.rtv, kClear);
                else draw(d, other);
                if (!c) {
                    ctx->CopyResource(d.tex, s.tex);
                } else {
                    const D3D11_BOX b = {k.x, k.y, 0, k.x + k.w, k.y + k.h, 1};
                    ctx->CopySubresourceRegion(d.tex, 0, k.dx, k.dy, 0, s.tex, 0, &b);
                }
                draw(s, other + 50);        // must not reach the copy
                if (r & 2) {                // read back a rectangle and the rest apart
                    const D3D11_BOX left = {0, 0, 0, k.dw / 2 + 1, k.dh, 1}, right = {k.dw / 2 + 1, 0, 0, k.dw, k.dh, 1};
                    ctx->CopySubresourceRegion(back, 0, 0, 0, 0, d.tex, 0, &left);
                    ctx->CopySubresourceRegion(back, 0, k.dw / 2 + 1, 0, 0, d.tex, 0, &right);
                } else {
                    ctx->CopyResource(back, d.tex);
                }
                ctx->ClearRenderTargetView(d.rtv, kClear);
                D3D11_MAPPED_SUBRESOURCE m = {};
                if (FAILED(ctx->Map(back, 0, D3D11_MAP_READ, 0, &m))) { std::printf("FAIL map\n"); ++failed; break; }
                unsigned wrong = 0, fx = 0, fy = 0, got = 0, want = 0;
                for (UINT y = 0; y < k.dh; ++y) {
                    const unsigned *row = (const unsigned *)((const char *)m.pData + (size_t)y * m.RowPitch);
                    for (UINT x = 0; x < k.dw; ++x) {
                        const bool in = x >= k.dx && x < k.dx + k.w && y >= k.dy && y < k.dy + k.h;
                        unsigned e = in ? pattern(x - k.dx + k.x, y - k.dy + k.y, key) : cleared ? 0 : pattern(x, y, other);
                        if (f.bgr) e = (e & 0xff00ff00) | (e >> 16 & 255) | (e & 255) << 16;
                        if (row[x] != e && !wrong++) { fx = x; fy = y; got = row[x]; want = e; }
                    }
                }
                ctx->Unmap(back, 0);
                ++checks;
                if (wrong) {
                    ++failed;
                    if (failed < 40)
                        std::printf("FAIL %s%s copy %u round %u: %u texels wrong, first (%u,%u) 0x%08x, expected 0x%08x\n",
                                    f.name, shared ? " shared" : "", c, r, wrong, fx, fy, got, want);
                }
            }
            back->Release();
            drop(&s);
            drop(&d);
        }
    }

    // How long the calls hold up the caller: copies of a drawn target and constant updates.
    Target s, d;
    makeTarget(&s, 1920, 1080, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, 0);
    makeTarget(&d, 1920, 1080, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, 0);
    LARGE_INTEGER f, t0, t1;
    QueryPerformanceFrequency(&f);
    double copyUs = 0, cbUs = 0;
    for (unsigned i = 0; i < 60; ++i) {
        QueryPerformanceCounter(&t0);
        constants(i);
        QueryPerformanceCounter(&t1);
        cbUs += (t1.QuadPart - t0.QuadPart) * 1e6 / f.QuadPart;
        draw(s, i);
        QueryPerformanceCounter(&t0);
        ctx->CopyResource(d.tex, s.tex);
        ctx->Flush();
        QueryPerformanceCounter(&t1);
        copyUs += (t1.QuadPart - t0.QuadPart) * 1e6 / f.QuadPart;
    }
    std::printf("%s copyrt: %u checks, %u failed; 1080p CopyResource %.0f us, constants %.0f us per call; device 0x%08lx\n",
                failed ? "FAIL" : "PASS", checks, failed, copyUs / 60, cbUs / 60, (unsigned long)dev->GetDeviceRemovedReason());
    return failed != 0;
}
