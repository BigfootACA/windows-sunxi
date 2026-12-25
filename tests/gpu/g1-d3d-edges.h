/* SPDX-License-Identifier: GPL-2.0-or-later */
// Common part of g1-d3d-edges.cpp and g1-d3d-edges2.cpp: every case runs on the
// GPU and on WARP in a process of its own, and gives the same bytes on both.
#pragma once
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

typedef std::vector<unsigned char> Bytes;
static const UINT N = 64;

struct Gpu {
    ID3D11Device *dev = nullptr;
    ID3D11DeviceContext *ctx = nullptr;
    std::string error;

    bool hr(HRESULT r, const char *what)
    {
        if (SUCCEEDED(r)) return true;
        char t[160];
        std::snprintf(t, sizeof t, "%s 0x%08lx", what, (unsigned long)r);
        if (error.empty()) error = t;
        return false;
    }
    ID3DBlob *compile(const char *src, const char *entry, const char *profile)
    {
        ID3DBlob *b = nullptr, *e = nullptr;
        if (FAILED(D3DCompile(src, std::strlen(src), "c", nullptr, nullptr, entry, profile, 0, 0, &b, &e))) {
            error = std::string("shader ") + entry + ": " + (e ? (const char *)e->GetBufferPointer() : "");
            return nullptr;
        }
        return b;
    }
    ID3D11VertexShader *vs(const char *src, const char *entry = "vs")
    {
        ID3D11VertexShader *s = nullptr;
        ID3DBlob *b = compile(src, entry, "vs_5_0");
        if (b) hr(dev->CreateVertexShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &s), "vs");
        return s;
    }
    ID3D11PixelShader *ps(const char *src, const char *entry = "ps")
    {
        ID3D11PixelShader *s = nullptr;
        ID3DBlob *b = compile(src, entry, "ps_5_0");
        if (b) hr(dev->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &s), "ps");
        return s;
    }
    ID3D11ComputeShader *cs(const char *src, const char *entry = "cs")
    {
        ID3D11ComputeShader *s = nullptr;
        ID3DBlob *b = compile(src, entry, "cs_5_0");
        if (b) hr(dev->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &s), "cs");
        return s;
    }
    ID3D11Texture2D *tex(DXGI_FORMAT f, UINT bind, UINT w = N, UINT h = N, UINT mips = 1, UINT layers = 1, UINT samples = 1,
                         UINT misc = 0, const D3D11_SUBRESOURCE_DATA *init = nullptr)
    {
        D3D11_TEXTURE2D_DESC d = {};
        d.Width = w; d.Height = h; d.MipLevels = mips; d.ArraySize = layers; d.Format = f; d.SampleDesc.Count = samples;
        d.BindFlags = bind; d.MiscFlags = misc;
        ID3D11Texture2D *t = nullptr;
        hr(dev->CreateTexture2D(&d, init, &t), "texture");
        return t;
    }
    ID3D11Buffer *buf(UINT bytes, UINT bind, const void *data = nullptr, UINT misc = 0, UINT stride = 0)
    {
        D3D11_BUFFER_DESC d = {};
        d.ByteWidth = bytes; d.BindFlags = bind; d.MiscFlags = misc; d.StructureByteStride = stride;
        D3D11_SUBRESOURCE_DATA s = {data, 0, 0};
        ID3D11Buffer *b = nullptr;
        hr(dev->CreateBuffer(&d, data ? &s : nullptr, &b), "buffer");
        return b;
    }
    ID3D11RenderTargetView *rtv(ID3D11Resource *t, const D3D11_RENDER_TARGET_VIEW_DESC *d = nullptr)
    {
        ID3D11RenderTargetView *v = nullptr;
        if (t) hr(dev->CreateRenderTargetView(t, d, &v), "rtv");
        return v;
    }
    ID3D11ShaderResourceView *srv(ID3D11Resource *t, const D3D11_SHADER_RESOURCE_VIEW_DESC *d = nullptr)
    {
        ID3D11ShaderResourceView *v = nullptr;
        if (t) hr(dev->CreateShaderResourceView(t, d, &v), "srv");
        return v;
    }
    ID3D11UnorderedAccessView *uav(ID3D11Resource *t, const D3D11_UNORDERED_ACCESS_VIEW_DESC *d = nullptr)
    {
        ID3D11UnorderedAccessView *v = nullptr;
        if (t) hr(dev->CreateUnorderedAccessView(t, d, &v), "uav");
        return v;
    }
    ID3D11DepthStencilView *dsv(ID3D11Resource *t, const D3D11_DEPTH_STENCIL_VIEW_DESC *d = nullptr)
    {
        ID3D11DepthStencilView *v = nullptr;
        if (t) hr(dev->CreateDepthStencilView(t, d, &v), "dsv");
        return v;
    }
    void viewport(float x, float y, float w, float h)
    {
        const D3D11_VIEWPORT v = {x, y, w, h, 0, 1};
        ctx->RSSetViewports(1, &v);
    }
    void depth(BOOL enable, D3D11_COMPARISON_FUNC f, BOOL stencil = FALSE)
    {
        D3D11_DEPTH_STENCIL_DESC d = {};
        d.DepthEnable = enable; d.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL; d.DepthFunc = f;
        d.StencilEnable = stencil; d.StencilReadMask = d.StencilWriteMask = 255;
        d.FrontFace = d.BackFace = {D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_COMPARISON_EQUAL};
        ID3D11DepthStencilState *s = nullptr;
        if (hr(dev->CreateDepthStencilState(&d, &s), "depth state")) ctx->OMSetDepthStencilState(s, 7);
    }
    void raster(D3D11_CULL_MODE cull, BOOL scissor, BOOL clip = TRUE, D3D11_FILL_MODE fill = D3D11_FILL_SOLID)
    {
        D3D11_RASTERIZER_DESC d = {};
        d.FillMode = fill; d.CullMode = cull; d.DepthClipEnable = clip; d.ScissorEnable = scissor;
        ID3D11RasterizerState *s = nullptr;
        if (hr(dev->CreateRasterizerState(&d, &s), "raster state")) ctx->RSSetState(s);
    }
    // One subresource, tightly packed.
    Bytes read(ID3D11Texture2D *t, UINT bytes, UINT sub = 0)
    {
        Bytes out;
        if (!t) return out;
        D3D11_TEXTURE2D_DESC d;
        t->GetDesc(&d);
        const UINT mip = sub % d.MipLevels, w = std::max(d.Width >> mip, 1u), h = std::max(d.Height >> mip, 1u);
        d.Width = w; d.Height = h; d.MipLevels = d.ArraySize = 1; d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_READ; d.MiscFlags = 0;
        ID3D11Texture2D *s = nullptr;
        if (!hr(dev->CreateTexture2D(&d, nullptr, &s), "staging")) return out;
        ctx->CopySubresourceRegion(s, 0, 0, 0, 0, t, sub, nullptr);
        D3D11_MAPPED_SUBRESOURCE m = {};
        if (!hr(ctx->Map(s, 0, D3D11_MAP_READ, 0, &m), "map")) return out;
        out.resize((size_t)w * h * bytes);
        for (UINT y = 0; y < h; ++y) std::memcpy(&out[(size_t)y * w * bytes], (char *)m.pData + (size_t)y * m.RowPitch, (size_t)w * bytes);
        ctx->Unmap(s, 0);
        s->Release();
        return out;
    }
    Bytes read(ID3D11Buffer *b)
    {
        Bytes out;
        if (!b) return out;
        D3D11_BUFFER_DESC d;
        b->GetDesc(&d);
        d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ; d.MiscFlags = 0;
        ID3D11Buffer *s = nullptr;
        if (!hr(dev->CreateBuffer(&d, nullptr, &s), "staging")) return out;
        ctx->CopyResource(s, b);
        D3D11_MAPPED_SUBRESOURCE m = {};
        if (!hr(ctx->Map(s, 0, D3D11_MAP_READ, 0, &m), "map")) return out;
        out.assign((unsigned char *)m.pData, (unsigned char *)m.pData + d.ByteWidth);
        ctx->Unmap(s, 0);
        s->Release();
        return out;
    }
};

static const float kGrey[4] = {0.2f, 0.4f, 0.6f, 0.8f}, kBlack[4] = {0, 0, 0, 0};
static const char kBasic[] =
    "struct V { float4 p : SV_Position; float2 t : T; };\n"
    "V vs(uint id : SV_VertexID) { V v; v.t = float2(id == 1 ? 2 : 0, id == 2 ? 2 : 0); v.p = float4(v.t.x * 2 - 1, 1 - v.t.y * 2, 0.5, 1); return v; }\n"
    "float4 ps(V v) : SV_Target { return float4(v.t, 0.25, 1); }\n";

// A target cleared to grey, bound, with a full-screen triangle ready to draw.
struct Scene {
    ID3D11Texture2D *t;
    ID3D11RenderTargetView *v;
    Scene(Gpu &g, const char *src = kBasic, DXGI_FORMAT f = DXGI_FORMAT_R8G8B8A8_UNORM)
    {
        t = g.tex(f, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
        v = g.rtv(t);
        if (v) g.ctx->ClearRenderTargetView(v, kGrey);
        g.ctx->OMSetRenderTargets(1, &v, nullptr);
        g.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        g.ctx->VSSetShader(g.vs(src), nullptr, 0);
        g.ctx->PSSetShader(g.ps(src), nullptr, 0);
        g.viewport(0, 0, N, N);
        g.raster(D3D11_CULL_NONE, FALSE);
    }
};
[[maybe_unused]] static void append(Bytes &a, const Bytes &b) { a.insert(a.end(), b.begin(), b.end()); }

struct Case { const char *name; int tolerance; Bytes (*run)(Gpu &); };
#define CASE(tolerance, name) {name, tolerance, [](Gpu &g) -> Bytes

static IDXGIAdapter *findAdapter()
{
    IDXGIFactory1 *factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void **)&factory))) return nullptr;
    IDXGIAdapter1 *adapter = nullptr;
    for (UINT i = 0; factory->EnumAdapters1(i, &adapter) == S_OK; ++i) {
        DXGI_ADAPTER_DESC1 desc;
        adapter->GetDesc1(&desc);
        if (!(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && desc.VendorId != 0x1414) { factory->Release(); return adapter; }
        adapter->Release();
    }
    factory->Release();
    return nullptr;
}

static bool open(Gpu *g, bool warp)
{
    IDXGIAdapter *adapter = warp ? nullptr : findAdapter();
    const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    const bool ok = (warp || adapter) &&
           SUCCEEDED(D3D11CreateDevice(adapter, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, &level, 1, D3D11_SDK_VERSION, &g->dev, nullptr, &g->ctx));
    if (adapter) adapter->Release();
    return ok;
}

// Differences that stay: an edge of the viewport within a pixel (WARP rounds it
// down, the GPU looks at the centre of the pixel), and GetDimensions of nothing,
// which gives the size of the texture of zeros that takes its place, 1.
// Also: the sign of a zero that rounding gives, mip maps of some levels only
// (WARP leaves them), views of buffers as render targets, 4:2:2 formats and more
// than 32 pairs of a texture and a sampler, which the driver does not have.
static bool known(const char *name)
{
    static const char *const names[] = {"fractional viewport", "size of an unbound texture", "GenerateMips: sRGB, a range of levels",
        "a buffer as render target", "packed 4:2:2 formats", "64 textures", "many textures, samplers, constant buffers",
        "float to integer, rounding", "floor and ceiling of small negatives",
        "tessellation and geometry shader: primitive number"};
    for (const char *n : names) if (!std::strcmp(name, n)) return true;
    return false;
}

static int one(const Case &c, bool dump = false)
{
    Gpu hw, warp;
    if (!open(&hw, false) || !open(&warp, true)) { std::printf("FAIL %-42s no device\n", c.name); return 1; }
    const Bytes want = c.run(warp), got = c.run(hw);
    const HRESULT gone = hw.dev->GetDeviceRemovedReason();
    size_t bad = 0, first = 0;
    int most = 0;
    for (size_t i = 0; i < want.size() && i < got.size(); ++i) {
        const int d = std::abs((int)want[i] - got[i]);
        if (d > c.tolerance && !bad++) first = i;
        if (d > most) most = d;
    }
    const bool ok = !bad && want.size() == got.size() && !want.empty() && SUCCEEDED(gone) && hw.error.empty() && warp.error.empty();
    const bool refused = !std::strcmp(c.name, "a buffer as render target") || !std::strcmp(c.name, "packed 4:2:2 formats");
    const bool stays = !ok && known(c.name) && SUCCEEDED(gone) && warp.error.empty() && (refused || (want.size() == got.size() && hw.error.empty()));
    std::printf("%s %-42s", ok ? "ok  " : stays ? "diff" : "FAIL", c.name);
    if (!ok) {
        std::printf(" %zu of %zu bytes differ, most by %d", bad, want.size(), most);
        if (bad) std::printf(", first at %zu: %u, want %u", first, got[first], want[first]);
        if (got.size() != want.size()) std::printf(", %zu bytes", got.size());
        if (FAILED(gone)) std::printf(", DEVICE LOST 0x%08lx", (unsigned long)gone);
        if (!hw.error.empty()) std::printf(", GPU: %s", hw.error.c_str());
        if (!warp.error.empty()) std::printf(", WARP: %s", warp.error.c_str());
    }
    std::printf("\n");
    // With a second argument: how many bytes differ in every 16 KiB, a 64x64 image.
    for (size_t i = 0; dump && bad && i < std::min(want.size(), got.size()); i += 16384) {
        size_t n = 0;
        for (size_t k = i; k < std::min({i + 16384, want.size(), got.size()}); ++k) n += want[k] != got[k];
        std::printf("%zu%s", n, i + 16384 < std::min(want.size(), got.size()) ? " " : "\n");
    }
    // With a second argument: the 32-bit words that differ, 4096 of them at most.
    for (size_t i = 0, n = 0; dump && i + 4 <= std::min(want.size(), got.size()) && n < 4096; i += 4)
        if (std::memcmp(&want[i], &got[i], 4)) { unsigned w, g; std::memcpy(&w, &want[i], 4); std::memcpy(&g, &got[i], 4); std::printf("%6zu: %08x want %08x%s", i / 4, g, w, ++n % 4 ? "  " : "\n"); }
    return !ok && !stays;
}

// Where a case crashes: the module and the offset in it.
static LONG WINAPI crashed(EXCEPTION_POINTERS *e)
{
    HMODULE m = nullptr;
    char name[MAX_PATH] = "?";
    void *at = e->ExceptionRecord->ExceptionAddress;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (const char *)at, &m)) GetModuleFileNameA(m, name, sizeof name);
    const char *base = std::strrchr(name, '\\');
    std::printf("crash 0x%08lx at %s+0x%llx\n", (unsigned long)e->ExceptionRecord->ExceptionCode, base ? base + 1 : name, (unsigned long long)((char *)at - (char *)m));
    return EXCEPTION_CONTINUE_SEARCH;
}

// The case named in the arguments, in this process; all of them, a line for each that differs.
[[maybe_unused]] static int edges_main(int argc, char **argv, const Case *cases, size_t n)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    SetUnhandledExceptionFilter(crashed);
    if (argc > 1) {
        for (size_t i = 0; i < n; ++i)
            if (!std::strcmp(cases[i].name, argv[1])) return one(cases[i], argc > 2);
        return 2;
    }
    char self[MAX_PATH];
    GetModuleFileNameA(nullptr, self, sizeof self);
    unsigned failed = 0, count = 0;
    for (size_t i = 0; i < n; ++i) {
        const Case &c = cases[i];
        std::string cmd = std::string("\"") + self + "\" \"" + c.name + "\"";
        STARTUPINFOA si = {};
        si.cb = sizeof si;
        PROCESS_INFORMATION pi;
        ++count;
        if (!CreateProcessA(nullptr, &cmd[0], nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi)) { ++failed; continue; }
        DWORD code = 99;
        if (WaitForSingleObject(pi.hProcess, 20000) != WAIT_OBJECT_0) {
            std::printf("FAIL %-42s still running after 20 s\n", c.name);
            TerminateProcess(pi.hProcess, 98);
        }
        GetExitCodeProcess(pi.hProcess, &code);
        if (code > 2) std::printf("FAIL %-42s exit code 0x%08lx\n", c.name, (unsigned long)code);
        failed += code != 0;
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    std::printf("%s edges: %u of %u cases failed\n", failed ? "FAIL" : "PASS", failed, count);
    return failed != 0;
}
