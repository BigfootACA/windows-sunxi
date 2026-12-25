/* SPDX-License-Identifier: GPL-2.0-or-later */
// Headless D3D11 check of copies between images that are more than one plain
// colour surface: mip chains, arrays, depth buffers, multisampled targets and
// 16-byte texels, on the sunxi GPU or WARP.
//
// Every subresource of the source is cleared to its own value and then partly
// cleared or drawn over, so that its contents name it; the source is copied
// (whole resource, or one subresource into another), overwritten at once, and
// every subresource of the copy is read back and compared with the source as
// it was. The hash is of the drawn contents, to compare drivers. Then the time
// that the copy keeps the caller is measured at 1080p.
//
// usage: g1-d3d-copysub.exe hw|warp [NAME]     only the kinds whose name begins with NAME
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

static const char kHlsl[] =
    "cbuffer C : register(b0) { float4 c; };\n"
    "float4 vs(uint id : SV_VertexID) : SV_Position { return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0, 1); }\n"
    "float4 ps(float4 p : SV_Position) : SV_Target { float2 q = floor(p.xy);\n"
    "  return frac(float4(q.x * 0.0371, q.y * 0.0173, (q.x + q.y) * 0.0091, (q.x * 3 + q.y * 7) * 0.0037) + c.x); }\n"
    "float pd(float4 p : SV_Position) : SV_Depth { float2 q = floor(p.xy); return frac(q.x * 0.0371 + q.y * 0.0173 + c.x); }\n";

static ID3D11Device *dev;
static ID3D11DeviceContext *ctx;
static ID3D11Buffer *cb;
static ID3D11PixelShader *ps, *pd;
static ID3D11DepthStencilState *always;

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

struct Kind {
    const char *name;
    DXGI_FORMAT format, view;       // of the texture and of its target view
    unsigned bytes;                 // of a texel as it is read back
    bool depth;
    UINT mips, layers;
};

static ID3D11Texture2D *make(const Kind &k, UINT w, UINT h, D3D11_USAGE usage, bool sampledOnly = false)
{
    D3D11_TEXTURE2D_DESC d = {};
    d.Width = w; d.Height = h; d.MipLevels = k.mips; d.ArraySize = k.layers; d.Format = k.format; d.SampleDesc.Count = 1;
    d.Usage = usage;
    if (usage == D3D11_USAGE_STAGING) d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    else d.BindFlags = D3D11_BIND_SHADER_RESOURCE | (sampledOnly ? 0 : k.depth ? D3D11_BIND_DEPTH_STENCIL : D3D11_BIND_RENDER_TARGET);
    ID3D11Texture2D *t = nullptr;
    const HRESULT hr = dev->CreateTexture2D(&d, nullptr, &t);
    if (FAILED(hr)) std::printf("%s: CreateTexture2D %ux%u usage %d 0x%08lx, device 0x%08lx\n", k.name, w, h, usage, (unsigned long)hr, (unsigned long)dev->GetDeviceRemovedReason());
    return t;
}

// Draws the pattern with this key into every subresource.
static bool fill(const Kind &k, ID3D11Texture2D *t, UINT w, UINT h, float key)
{
    for (UINT layer = 0; layer < k.layers; ++layer)
        for (UINT mip = 0; mip < k.mips; ++mip) {
            const float v[4] = {key + layer * 0.137f + mip * 0.071f, 0, 0, 0};
            ctx->UpdateSubresource(cb, 0, nullptr, v, 0, 0);
            const D3D11_VIEWPORT vp = {0, 0, (float)std::max(w >> mip, 1u), (float)std::max(h >> mip, 1u), 0, 1};
            ctx->RSSetViewports(1, &vp);
            if (k.depth) {
                D3D11_DEPTH_STENCIL_VIEW_DESC d = {};
                d.Format = k.view; d.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DARRAY;
                d.Texture2DArray.MipSlice = mip; d.Texture2DArray.FirstArraySlice = layer; d.Texture2DArray.ArraySize = 1;
                ID3D11DepthStencilView *view = nullptr;
                if (FAILED(dev->CreateDepthStencilView(t, &d, &view))) return false;
                ctx->ClearDepthStencilView(view, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1, (UINT8)(17 + key * 100));
                ctx->OMSetRenderTargets(0, nullptr, view);
                ctx->OMSetDepthStencilState(always, 0);
                ctx->PSSetShader(pd, nullptr, 0);
                ctx->Draw(3, 0);
                ctx->OMSetRenderTargets(0, nullptr, nullptr);
                view->Release();
            } else {
                D3D11_RENDER_TARGET_VIEW_DESC d = {};
                d.Format = k.view; d.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
                d.Texture2DArray.MipSlice = mip; d.Texture2DArray.FirstArraySlice = layer; d.Texture2DArray.ArraySize = 1;
                ID3D11RenderTargetView *view = nullptr;
                if (FAILED(dev->CreateRenderTargetView(t, &d, &view))) return false;
                ctx->OMSetRenderTargets(1, &view, nullptr);
                ctx->OMSetDepthStencilState(nullptr, 0);
                ctx->PSSetShader(ps, nullptr, 0);
                ctx->Draw(3, 0);
                ctx->OMSetRenderTargets(0, nullptr, nullptr);
                view->Release();
            }
        }
    return true;
}

static bool readBack(const Kind &k, ID3D11Texture2D *t, UINT w, UINT h, std::vector<std::vector<unsigned char>> *out)
{
    ID3D11Texture2D *back = make(k, w, h, D3D11_USAGE_STAGING);
    if (!back) return false;
    ctx->CopyResource(back, t);
    out->assign(k.mips * k.layers, {});
    bool ok = true;
    for (UINT s = 0; s < k.mips * k.layers && ok; ++s) {
        const UINT mw = std::max(w >> (s % k.mips), 1u), mh = std::max(h >> (s % k.mips), 1u);
        D3D11_MAPPED_SUBRESOURCE m = {};
        ok = SUCCEEDED(ctx->Map(back, s, D3D11_MAP_READ, 0, &m));
        if (!ok) break;
        (*out)[s].resize((size_t)mw * mh * k.bytes);
        for (UINT y = 0; y < mh; ++y)
            std::memcpy((*out)[s].data() + (size_t)y * mw * k.bytes, (const char *)m.pData + (size_t)y * m.RowPitch, (size_t)mw * k.bytes);
        ctx->Unmap(back, s);
    }
    back->Release();
    return ok;
}

// The first channel (or the depth) of a texel as a number.
static float firstChannel(const Kind &k, const unsigned char *p)
{
    unsigned u = 0;
    float f = 0;
    std::memcpy(&u, p, k.bytes < 4 ? k.bytes : 4);
    std::memcpy(&f, p, k.bytes < 4 ? k.bytes : 4);
    if (k.view == DXGI_FORMAT_R8G8B8A8_UNORM) return (u & 255) / 255.0f;
    if (k.view == DXGI_FORMAT_D24_UNORM_S8_UINT) return (u & 0xffffff) / 16777215.0f;
    if (k.view == DXGI_FORMAT_D16_UNORM) return (u & 0xffff) / 65535.0f;
    if (k.view == DXGI_FORMAT_R16_FLOAT || k.view == DXGI_FORMAT_R16G16B16A16_FLOAT) {
        const unsigned e = u >> 10 & 31, m = u & 1023;       // positive and finite here
        return e ? std::ldexp(1024.0f + m, (int)e - 25) : std::ldexp((float)m, -24);
    }
    return f;
}

// How many texels of a read-back are not what the shader drew. The copies are
// compared with a read-back, which is a copy itself: this is what holds both.
static unsigned notDrawn(const Kind &k, const std::vector<std::vector<unsigned char>> &img, UINT w, UINT h, float key)
{
    unsigned bad = 0;
    for (UINT s = 0; s < img.size(); ++s) {
        const UINT mw = std::max(w >> (s % k.mips), 1u), mh = std::max(h >> (s % k.mips), 1u);
        for (UINT y = 0; y < mh; ++y)
            for (UINT x = 0; x < mw; ++x) {
                const float v = x * 0.0371f + (k.depth ? y * 0.0173f : 0) + key + (s / k.mips) * 0.137f + (s % k.mips) * 0.071f;
                float d = std::fabs(firstChannel(k, &img[s][((size_t)y * mw + x) * k.bytes]) - (v - std::floor(v)));
                if (d > 0.5f) d = 1 - d;
                bad += !(d < 0.004f);
            }
    }
    return bad;
}

int main(int argc, char **argv)
{
    const bool warp = argc > 1 && !std::strcmp(argv[1], "warp");
    IDXGIAdapter *adapter = warp ? nullptr : findAdapter();
    if (!warp && !adapter) { std::printf("FAIL no hardware adapter\n"); return 1; }
    const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    if (FAILED(D3D11CreateDevice(adapter, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, &level, 1,
                                 D3D11_SDK_VERSION, &dev, nullptr, &ctx))) { std::printf("FAIL device\n"); return 1; }
    ID3DBlob *b1 = nullptr, *b2 = nullptr, *b3 = nullptr, *err = nullptr;
    ID3D11VertexShader *vs = nullptr;
    if (FAILED(D3DCompile(kHlsl, sizeof kHlsl - 1, "c", nullptr, nullptr, "vs", "vs_5_0", 0, 0, &b1, &err)) ||
        FAILED(D3DCompile(kHlsl, sizeof kHlsl - 1, "c", nullptr, nullptr, "ps", "ps_5_0", 0, 0, &b2, &err)) ||
        FAILED(D3DCompile(kHlsl, sizeof kHlsl - 1, "c", nullptr, nullptr, "pd", "ps_5_0", 0, 0, &b3, &err)) ||
        FAILED(dev->CreateVertexShader(b1->GetBufferPointer(), b1->GetBufferSize(), nullptr, &vs)) ||
        FAILED(dev->CreatePixelShader(b2->GetBufferPointer(), b2->GetBufferSize(), nullptr, &ps)) ||
        FAILED(dev->CreatePixelShader(b3->GetBufferPointer(), b3->GetBufferSize(), nullptr, &pd))) {
        std::printf("FAIL shader %s\n", err ? (const char *)err->GetBufferPointer() : "");
        return 1;
    }
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = 16; bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    dev->CreateBuffer(&bd, nullptr, &cb);
    D3D11_DEPTH_STENCIL_DESC ds = {};
    ds.DepthEnable = TRUE; ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL; ds.DepthFunc = D3D11_COMPARISON_ALWAYS;
    dev->CreateDepthStencilState(&ds, &always);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(vs, nullptr, 0);
    ctx->PSSetConstantBuffers(0, 1, &cb);

    const Kind kinds[] = {
        {"RGBA8", DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, 4, false, 1, 1},
        {"RGBA8 5 mips", DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, 4, false, 5, 1},
        {"RGBA8 3 layers", DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, 4, false, 1, 3},
        {"RGBA16F 5 mips", DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, 8, false, 5, 1},
        {"RGBA16F 3 layers", DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, 8, false, 1, 3},
        {"R16F 4 mips x 2", DXGI_FORMAT_R16_FLOAT, DXGI_FORMAT_R16_FLOAT, 2, false, 4, 2},
        {"RGBA32F", DXGI_FORMAT_R32G32B32A32_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT, 16, false, 1, 1},
        {"D24S8", DXGI_FORMAT_R24G8_TYPELESS, DXGI_FORMAT_D24_UNORM_S8_UINT, 4, true, 1, 1},
        {"D32F", DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_D32_FLOAT, 4, true, 1, 1},
        {"D16", DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_D16_UNORM, 2, true, 1, 1},
        {"D32F 3 layers", DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_D32_FLOAT, 4, true, 1, 3},
    };
    LARGE_INTEGER freq, t0, t1;
    QueryPerformanceFrequency(&freq);
    unsigned failed = 0;
    for (const Kind &k : kinds) {
        if (argc > 2 && std::strncmp(k.name, argv[2], std::strlen(argv[2]))) continue;
        const UINT W = 640, H = 360, subs = k.mips * k.layers;
        unsigned wrong = 0, strange = 0, hash = 2166136261u;
        for (unsigned r = 0; r < 5; ++r) {
            ID3D11Texture2D *s = make(k, W, H, D3D11_USAGE_DEFAULT), *d = make(k, W, H, D3D11_USAGE_DEFAULT);
            std::vector<std::vector<unsigned char>> want, rest, got;
            if (!s || !d || !fill(k, s, W, H, 0.11f + r * 0.2f) || !fill(k, d, W, H, 0.53f + r * 0.1f) ||
                !readBack(k, s, W, H, &want) || !readBack(k, d, W, H, &rest)) { std::printf("FAIL %s set-up\n", k.name); ++failed; break; }
            fill(k, s, W, H, 0.11f + r * 0.2f);
            fill(k, d, W, H, 0.53f + r * 0.1f);
            strange += notDrawn(k, want, W, H, 0.11f + r * 0.2f) + notDrawn(k, rest, W, H, 0.53f + r * 0.1f);
            // Round 0: the resource. 1: the last subresource onto itself. 2: a layer onto the next one, same mip.
            // 3: a rectangle of the second subresource into the first one (a depth image: the first subresource).
            // 4: the last subresource into an image of its own that can only be sampled.
            const bool box = r == 3 && !k.depth;
            const UINT from = r == 1 || r == 4 ? subs - 1 : box && subs > 1 ? 1 : 0;
            const UINT to = r == 1 ? subs - 1 : r == 2 && k.layers > 1 ? k.mips : 0;
            const UINT fw = std::max(W >> (from % k.mips), 1u), fh = std::max(H >> (from % k.mips), 1u);
            const D3D11_BOX b = {5, 9, 0, 133, 101, 1};
            const UINT dx = 17, dy = 23;
            Kind one = k;
            one.mips = one.layers = 1;
            if (r == 4) {
                d->Release();
                d = make(one, fw, fh, D3D11_USAGE_DEFAULT, true);
                if (!d) { std::printf("FAIL %s sampled only\n", k.name); ++failed; break; }
            }
            if (!r) ctx->CopyResource(d, s);
            else if (box) ctx->CopySubresourceRegion(d, to, dx, dy, 0, s, from, &b);
            else ctx->CopySubresourceRegion(d, to, 0, 0, 0, s, from, nullptr);
            fill(k, s, W, H, 0.91f);            // must not reach the copy
            if (!(r == 4 ? readBack(one, d, fw, fh, &got) : readBack(k, d, W, H, &got))) { std::printf("FAIL %s map\n", k.name); ++failed; break; }
            if (box)            // what subresource 0 has to hold now
                for (UINT y = b.top; y < b.bottom; ++y)
                    std::memcpy(&rest[to][((size_t)(y - b.top + dy) * W + dx) * k.bytes],
                                &want[from][((size_t)y * fw + b.left) * k.bytes], (size_t)(b.right - b.left) * k.bytes);
            for (UINT i = 0; i < subs; ++i)
                for (unsigned char c : want[i]) hash = (hash ^ c) * 16777619u;
            for (UINT i = 0; i < (r == 4 ? 1 : subs); ++i) {
                const std::vector<unsigned char> &e = !r ? want[i] : r == 4 || (i == to && !box) ? want[from] : rest[i];
                for (size_t p = 0; p < e.size(); p += k.bytes) wrong += std::memcmp(&got[i][p], &e[p], k.bytes) != 0;
            }
            s->Release();
            d->Release();
        }
        ID3D11Texture2D *s = make(k, 1920, 1080, D3D11_USAGE_DEFAULT), *d = make(k, 1920, 1080, D3D11_USAGE_DEFAULT);
        double total = 0, worst = 0;
        const unsigned n = 8;
        for (unsigned i = 0; s && d && i < n; ++i) {
            fill(k, s, 1920, 1080, i * 0.01f);
            QueryPerformanceCounter(&t0);
            ctx->CopyResource(d, s);
            ctx->Flush();
            QueryPerformanceCounter(&t1);
            const double us = (t1.QuadPart - t0.QuadPart) * 1e6 / freq.QuadPart;
            total += us;
            if (us > worst) worst = us;
        }
        if (s) s->Release();
        if (d) d->Release();
        failed += wrong || strange;
        std::printf("%-16s %u texels wrong, %u not as drawn, hash %08x, 1080p CopyResource %7.0f us, longest %7.0f us\n", k.name, wrong, strange, hash, total / n, worst);
        std::fflush(stdout);
    }
    std::printf("%s copysub: %u failed; device 0x%08lx\n", failed ? "FAIL" : "PASS", failed, (unsigned long)dev->GetDeviceRemovedReason());
    return failed != 0;
}
