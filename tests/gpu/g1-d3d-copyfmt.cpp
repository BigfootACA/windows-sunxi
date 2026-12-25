/* SPDX-License-Identifier: GPL-2.0-or-later */
// Headless D3D11 check of CopyResource and CopySubresourceRegion between render
// targets of the formats that games post-process in, on the sunxi GPU or WARP.
//
// A target is drawn with a pattern (values below zero and above one where the
// format has them), read back, copied into a second target of the format, whole
// or as a rectangle with odd edges, and drawn over at once. The copy must equal
// what was read back, bit for bit, and must leave the rest of the target alone.
// A second kind of destination can only be sampled. The hash is of the drawn
// contents: it must not change with the way in which a driver reads them back.
// Then the time that a 1080p CopyResource keeps the caller is measured.
//
// usage: g1-d3d-copyfmt.exe hw|warp
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <cstdio>
#include <cstring>
#include <vector>

static const char kHlsl[] =
    "cbuffer C : register(b0) { float4 c; };\n"
    "float4 vs(uint id : SV_VertexID) : SV_Position { return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0, 1); }\n"
    "float4 ps(float4 p : SV_Position) : SV_Target { float2 q = floor(p.xy);\n"
    "  return float4(frac(q.x * 0.0371 + c.x), frac(q.y * 0.0173 + c.x), frac((q.x + q.y) * 0.0091 + c.x),\n"
    "                frac((q.x * 3 + q.y * 7) * 0.0037 + c.x)) * c.y + c.z; }\n";

static ID3D11Device *dev;
static ID3D11DeviceContext *ctx;
static ID3D11Buffer *cb;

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

struct Target { ID3D11Texture2D *tex; ID3D11RenderTargetView *rtv; UINT w, h; };

static bool makeTarget(Target *t, UINT w, UINT h, DXGI_FORMAT format, bool sampledOnly = false)
{
    D3D11_TEXTURE2D_DESC d = {};
    d.Width = w; d.Height = h; d.MipLevels = d.ArraySize = 1; d.Format = format; d.SampleDesc.Count = 1;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE | (sampledOnly ? 0 : D3D11_BIND_RENDER_TARGET);
    *t = {nullptr, nullptr, w, h};
    return SUCCEEDED(dev->CreateTexture2D(&d, nullptr, &t->tex)) &&
           (sampledOnly || SUCCEEDED(dev->CreateRenderTargetView(t->tex, nullptr, &t->rtv)));
}

static void drop(Target *t) { if (t->rtv) t->rtv->Release(); if (t->tex) t->tex->Release(); }

static void draw(const Target &t, float key, float scale, float offset)
{
    const float v[4] = {key, scale, offset, 0};
    ctx->UpdateSubresource(cb, 0, nullptr, v, 0, 0);
    const D3D11_VIEWPORT vp = {0, 0, (float)t.w, (float)t.h, 0, 1};
    ctx->RSSetViewports(1, &vp);
    ctx->OMSetRenderTargets(1, &t.rtv, nullptr);
    ctx->Draw(3, 0);
    ID3D11RenderTargetView *none = nullptr;
    ctx->OMSetRenderTargets(1, &none, nullptr);
}

static bool readBack(const Target &t, unsigned bytes, std::vector<unsigned char> *out)
{
    D3D11_TEXTURE2D_DESC d = {};
    t.tex->GetDesc(&d);
    d.BindFlags = 0; d.Usage = D3D11_USAGE_STAGING; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D *back = nullptr;
    if (FAILED(dev->CreateTexture2D(&d, nullptr, &back))) return false;
    ctx->CopyResource(back, t.tex);
    D3D11_MAPPED_SUBRESOURCE m = {};
    const bool ok = SUCCEEDED(ctx->Map(back, 0, D3D11_MAP_READ, 0, &m));
    if (ok) {
        out->resize((size_t)t.w * t.h * bytes);
        for (UINT y = 0; y < t.h; ++y)
            std::memcpy(out->data() + (size_t)y * t.w * bytes, (const char *)m.pData + (size_t)y * m.RowPitch, (size_t)t.w * bytes);
        ctx->Unmap(back, 0);
    }
    back->Release();
    return ok;
}

int main(int argc, char **argv)
{
    const bool warp = argc > 1 && !std::strcmp(argv[1], "warp");
    IDXGIAdapter *adapter = warp ? nullptr : findAdapter();
    if (!warp && !adapter) { std::printf("FAIL no hardware adapter\n"); return 1; }
    const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    if (FAILED(D3D11CreateDevice(adapter, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, &level, 1,
                                 D3D11_SDK_VERSION, &dev, nullptr, &ctx))) { std::printf("FAIL device\n"); return 1; }
    ID3DBlob *b1 = nullptr, *b2 = nullptr, *err = nullptr;
    ID3D11VertexShader *vs = nullptr;
    ID3D11PixelShader *ps = nullptr;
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
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(vs, nullptr, 0);
    ctx->PSSetShader(ps, nullptr, 0);
    ctx->PSSetConstantBuffers(0, 1, &cb);

    struct Format { const char *name; DXGI_FORMAT format; unsigned bytes; bool wide; } formats[] = {
        {"R8G8B8A8", DXGI_FORMAT_R8G8B8A8_UNORM, 4, false},
        {"R10G10B10A2", DXGI_FORMAT_R10G10B10A2_UNORM, 4, false},
        {"R11G11B10F", DXGI_FORMAT_R11G11B10_FLOAT, 4, true},
        {"R16G16B16A16F", DXGI_FORMAT_R16G16B16A16_FLOAT, 8, true},
        {"R16G16F", DXGI_FORMAT_R16G16_FLOAT, 4, true},
        {"R16F", DXGI_FORMAT_R16_FLOAT, 2, true},
        {"R32F", DXGI_FORMAT_R32_FLOAT, 4, true},
        {"R8", DXGI_FORMAT_R8_UNORM, 1, false},
        {"R8G8", DXGI_FORMAT_R8G8_UNORM, 2, false},
    };
    LARGE_INTEGER freq, t0, t1;
    QueryPerformanceFrequency(&freq);
    unsigned failed = 0;
    for (const Format &f : formats) {
        const UINT W = 645, H = 363;
        unsigned wrong = 0;
        unsigned hash = 2166136261u;
        for (unsigned n = 0; n < 12; ++n) {
            const unsigned r = n & 3;
            const bool sampledOnly = n >= 8;
            // The second four: too small for the normal range of 16-bit floats.
            const float scale = !f.wide ? 1.0f : n >> 2 == 1 ? 1e-5f : 9.0f, offset = f.wide && n >> 2 != 1 ? -4.0f : 0.0f;
            Target s, d;
            std::vector<unsigned char> want, rest, got;
            if (!makeTarget(&s, W, H, f.format) || !makeTarget(&d, W, H, f.format, sampledOnly)) { std::printf("FAIL %s targets\n", f.name); ++failed; break; }
            draw(s, 0.11f + r * 0.2f, scale, offset);
            if (!sampledOnly) draw(d, 0.53f + r * 0.1f, scale, offset);
            if (!readBack(s, f.bytes, &want) || !readBack(d, f.bytes, &rest)) { std::printf("FAIL %s map\n", f.name); ++failed; break; }
            draw(s, 0.11f + r * 0.2f, scale, offset);          // compressed again, as a frame leaves it
            if (!sampledOnly) draw(d, 0.53f + r * 0.1f, scale, offset);
            for (unsigned char c : want) hash = (hash ^ c) * 16777619u;
            D3D11_BOX b = {0, 0, 0, W, H, 1};
            UINT dx = 0, dy = 0;
            if (r & 1) { b = {13, 7, 0, 314, 152, 1}; dx = 33 * (r >> 1); dy = 70 * (r >> 1); }
            if (r & 1) ctx->CopySubresourceRegion(d.tex, 0, dx, dy, 0, s.tex, 0, &b);
            else ctx->CopyResource(d.tex, s.tex);
            draw(s, 0.91f, scale, offset);                     // must not reach the copy
            if (!readBack(d, f.bytes, &got)) { std::printf("FAIL %s map\n", f.name); ++failed; break; }
            for (UINT y = 0; y < H; ++y)
                for (UINT x = 0; x < W; ++x) {
                    const bool in = x >= dx && x < dx + (b.right - b.left) && y >= dy && y < dy + (b.bottom - b.top);
                    const unsigned char *e = in ? &want[((size_t)(y - dy + b.top) * W + x - dx + b.left) * f.bytes]
                                                : &rest[((size_t)y * W + x) * f.bytes];
                    wrong += std::memcmp(&got[((size_t)y * W + x) * f.bytes], e, f.bytes) != 0;
                }
            drop(&s);
            drop(&d);
        }
        Target s, d;
        double total = 0, worst = 0;
        if (makeTarget(&s, 1920, 1080, f.format) && makeTarget(&d, 1920, 1080, f.format))
            for (unsigned i = 0; i < 40; ++i) {
                draw(s, i * 0.01f, f.wide ? 9.0f : 1.0f, f.wide ? -4.0f : 0.0f);
                QueryPerformanceCounter(&t0);
                ctx->CopyResource(d.tex, s.tex);
                ctx->Flush();
                QueryPerformanceCounter(&t1);
                const double us = (t1.QuadPart - t0.QuadPart) * 1e6 / freq.QuadPart;
                total += us;
                if (us > worst) worst = us;
            }
        drop(&s);
        drop(&d);
        failed += wrong != 0;
        std::printf("%-14s %u texels wrong, hash %08x, 1080p CopyResource %6.0f us, longest %6.0f us\n", f.name, wrong, hash, total / 40, worst);
    }
    std::printf("%s copyfmt: %u failed; device 0x%08lx\n", failed ? "FAIL" : "PASS", failed, (unsigned long)dev->GetDeviceRemovedReason());
    return failed != 0;
}
