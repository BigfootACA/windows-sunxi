/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * g1-d3d-drawrate.cpp: what a Direct3D 11 draw call costs on the CPU. Every
 * draw gets its own constants (Map DISCARD) and covers a few pixels of a small
 * off-screen target, so the runtime and the user-mode driver are the limit and
 * not the GPU. Built for each architecture it shows the price of emulation.
 *
 *   g1-d3d-drawrate.exe [draws per frame=2000] [frames=100]
 *   aarch64-w64-mingw32-clang++ -O2 -static g1-d3d-drawrate.cpp -ld3d11 -ldxgi -ld3dcompiler
 */
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <cstdio>
#include <cstdlib>
#include <cwchar>

#define CHECK(x) do { HRESULT hr_ = (x); if (FAILED(hr_)) { \
    std::printf("FAIL %s: 0x%08lx\n", #x, (unsigned long)hr_); return 1; } } while (0)

static const char g_hlsl[] =
    "cbuffer C : register(b0) { float2 at; float2 pad; float4 color; };\n"
    "float4 vs(uint i : SV_VertexID) : SV_Position {\n"
    "    return float4(at + float2(i & 1, i >> 1) * 0.0625, 0, 1); }\n"
    "float4 ps() : SV_Target { return color; }\n";

static double Now()
{
    LARGE_INTEGER f, t;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart * 1000.0 / (double)f.QuadPart;
}

int main(int argc, char **argv)
{
    const int draws = argc > 1 ? std::atoi(argv[1]) : 2000, frames = argc > 2 ? std::atoi(argv[2]) : 100;
    if (draws < 1 || frames < 1) return 2;
    IDXGIFactory1 *factory = nullptr;
    IDXGIAdapter1 *adapter = nullptr;
    CHECK(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void **)&factory));
    for (UINT i = 0; factory->EnumAdapters1(i, &adapter) == S_OK; ++i) {
        DXGI_ADAPTER_DESC1 d;
        adapter->GetDesc1(&d);
        if (!(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) { std::printf("%ls\n", d.Description); break; }
        adapter->Release();
        adapter = nullptr;
    }
    if (!adapter) { std::printf("FAIL no hardware adapter\n"); return 1; }

    ID3D11Device *dev = nullptr;
    ID3D11DeviceContext *ctx = nullptr;
    double t0 = Now();
    CHECK(D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx));
    std::printf("device created in %.1f ms\n", Now() - t0);

    ID3DBlob *vsb = nullptr, *psb = nullptr;
    CHECK(D3DCompile(g_hlsl, sizeof(g_hlsl) - 1, nullptr, nullptr, nullptr, "vs", "vs_4_0", 0, 0, &vsb, nullptr));
    CHECK(D3DCompile(g_hlsl, sizeof(g_hlsl) - 1, nullptr, nullptr, nullptr, "ps", "ps_4_0", 0, 0, &psb, nullptr));
    ID3D11VertexShader *vs = nullptr;
    ID3D11PixelShader *ps = nullptr;
    CHECK(dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs));
    CHECK(dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps));

    D3D11_TEXTURE2D_DESC td = {};
    td.Width = td.Height = 64;
    td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    ID3D11Texture2D *target = nullptr, *staging = nullptr;
    ID3D11RenderTargetView *rtv = nullptr;
    CHECK(dev->CreateTexture2D(&td, nullptr, &target));
    CHECK(dev->CreateRenderTargetView(target, nullptr, &rtv));
    td.BindFlags = 0;
    td.Usage = D3D11_USAGE_STAGING;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    CHECK(dev->CreateTexture2D(&td, nullptr, &staging));

    struct { float at[2], pad[2], color[4]; } c = {};
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = sizeof(c);
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    ID3D11Buffer *cb = nullptr;
    CHECK(dev->CreateBuffer(&bd, nullptr, &cb));
    D3D11_RASTERIZER_DESC rd = {};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    ID3D11RasterizerState *rs = nullptr;
    CHECK(dev->CreateRasterizerState(&rd, &rs));

    const D3D11_VIEWPORT vp = { 0, 0, 64, 64, 0, 1 };
    const float black[4] = {};
    ctx->OMSetRenderTargets(1, &rtv, nullptr);
    ctx->RSSetViewports(1, &vp);
    ctx->RSSetState(rs);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    ctx->VSSetShader(vs, nullptr, 0);
    ctx->PSSetShader(ps, nullptr, 0);
    ctx->VSSetConstantBuffers(0, 1, &cb);
    ctx->PSSetConstantBuffers(0, 1, &cb);

    double record = 0, total = 0;
    int wrong = 0;
    for (int f = -5; f < frames; ++f) {             /* five to warm up */
        t0 = Now();
        ctx->ClearRenderTargetView(rtv, black);
        for (int i = 0; i < draws; ++i) {
            /* 32 x 32 squares of 2 x 2 pixels; the last 1024 draws are seen */
            const int cell = i % 1024;
            c.at[0] = -1.0f + (float)(cell % 32) * 0.0625f;
            c.at[1] = 1.0f - (float)(cell / 32 + 1) * 0.0625f;
            c.color[0] = (float)(i % 256) / 255.0f;
            c.color[1] = (float)(i / 256 % 256) / 255.0f;
            c.color[3] = 1.0f;
            D3D11_MAPPED_SUBRESOURCE m;
            CHECK(ctx->Map(cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m));
            CopyMemory(m.pData, &c, sizeof(c));
            ctx->Unmap(cb, 0);
            ctx->Draw(4, 0);
        }
        const double t1 = Now();
        ctx->CopyResource(staging, target);
        D3D11_MAPPED_SUBRESOURCE m;
        CHECK(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m));
        const double t2 = Now();
        for (int cell = 0; cell < 1024; ++cell) {
            int last = cell < draws ? cell + (draws - 1 - cell) / 1024 * 1024 : -1;
            const BYTE *p = (const BYTE *)m.pData + (cell / 32 * 2) * m.RowPitch + (cell % 32 * 2) * 4;
            if (p[0] != (last < 0 ? 0 : last % 256) || p[1] != (last < 0 ? 0 : last / 256 % 256)) ++wrong;
        }
        ctx->Unmap(staging, 0);
        if (f < 0) continue;
        record += t1 - t0;
        total += t2 - t0;
    }
    std::printf("%d draws x %d frames: %.2f us per draw on the CPU, %.2f ms per frame with the GPU, %d wrong cells\n",
                draws, frames, record * 1000.0 / draws / frames, total / frames, wrong);
    std::printf("%s\n", wrong ? "FAIL" : "PASS");
    return wrong != 0;
}
