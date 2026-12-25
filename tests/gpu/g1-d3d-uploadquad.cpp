/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * g1-d3d-uploadquad.cpp: GPU time of showing a CPU-written frame with a full-screen quad, by how it is done:
 * the kind of texture, the filter, whether the target is cleared first, what the target is. Programs that render
 * with another API and show the result through a Direct3D 11 window do exactly this every frame.
 * Time = from Flush until the event query is done, mean of the frames after the first ten.
 *
 *   g1-d3d-uploadquad.exe out.txt [width=1920] [height=1080] [only cases with this in their name]
 *   aarch64-w64-mingw32-clang++ -O2 -std=c++17 -static g1-d3d-uploadquad.cpp -ld3d11 -ldxgi -ld3dcompiler -luser32
 */
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>

static double Now()
{
    LARGE_INTEGER c, f;
    QueryPerformanceCounter(&c);
    QueryPerformanceFrequency(&f);
    return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
}

static const char kShader[] =
    "Texture2D t : register(t0); SamplerState s : register(s0);\n"
    "struct V { float4 p : SV_Position; float2 u : TEXCOORD; };\n"
    "V vs(uint i : SV_VertexID) { V o; o.u = float2((i << 1) & 2, i & 2); o.p = float4(o.u * float2(2, -2) + float2(-1, 1), 0, 1); return o; }\n"
    "float4 ps(V v) : SV_Target { return t.Sample(s, v.u); }\n"
    "float4 psload(V v) : SV_Target { return t.Load(int3(v.p.xy, 0)); }\n"
    "float4 psflat(V v) : SV_Target { return float4(v.u, 0, 1); }\n";

enum Texture { Dynamic, Default, Drawn };
struct Case { const char *Name; Texture Tex; const char *Ps; bool Linear, Clear, Blend, Window; };
static const Case kCases[] = {
    {"flat colour, offscreen, clear           ", Default, "psflat", false, true, false, false},
    {"dynamic, point, clear                   ", Dynamic, "ps", false, true, false, false},
    {"dynamic, linear, clear                  ", Dynamic, "ps", true, true, false, false},
    {"dynamic, linear, no clear               ", Dynamic, "ps", true, false, false, false},
    {"dynamic, linear, clear, blend           ", Dynamic, "ps", true, true, true, false},
    {"dynamic, Load, clear                    ", Dynamic, "psload", false, true, false, false},
    {"UpdateSubresource, linear, clear        ", Default, "ps", true, true, false, false},
    {"GPU-drawn texture, linear, clear        ", Drawn, "ps", true, true, false, false},
    {"window: flat colour, clear              ", Default, "psflat", false, true, false, true},
    {"window: dynamic, linear, clear          ", Dynamic, "ps", true, true, false, true},
    {"window: dynamic, linear, no clear       ", Dynamic, "ps", true, false, false, true},
    {"window: UpdateSubresource, linear, clear", Default, "ps", true, true, false, true},
};

int main(int argc, char **argv)
{
    FILE *out = argc > 1 ? fopen(argv[1], "w") : stdout;
    if (!out) return 2;
    const UINT W = argc > 2 ? atoi(argv[2]) : 1920, H = argc > 3 ? atoi(argv[3]) : 1080;
    WNDCLASSA wc = {};
    wc.lpfnWndProc = DefWindowProcA; wc.hInstance = GetModuleHandleA(nullptr); wc.lpszClassName = "uploadquad";
    RegisterClassA(&wc);
    HWND w = CreateWindowExA(WS_EX_TOPMOST, "uploadquad", "uploadquad", WS_POPUP | WS_VISIBLE, 0, 0, W, H, nullptr, nullptr, wc.hInstance, nullptr);
    DXGI_SWAP_CHAIN_DESC sd = {};
    sd.BufferDesc.Width = W; sd.BufferDesc.Height = H; sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.SampleDesc.Count = 1; sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sd.BufferCount = 1; sd.OutputWindow = w; sd.Windowed = TRUE;
    ID3D11Device *d; ID3D11DeviceContext *c; IDXGISwapChain *sc;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &sd, &sc, &d, nullptr, &c);
    if (FAILED(hr)) { fprintf(out, "FAIL device 0x%08lx\n", hr); return 1; }
    ID3D11Texture2D *bb, *off, *dyn, *def, *drawn;
    ID3D11RenderTargetView *bbv, *offv, *drawnv;
    ID3D11ShaderResourceView *sDyn, *sDef, *sDrawn;
    sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void **)&bb); d->CreateRenderTargetView(bb, nullptr, &bbv);
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = W; td.Height = H; td.MipLevels = td.ArraySize = 1; td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    d->CreateTexture2D(&td, nullptr, &off); d->CreateRenderTargetView(off, nullptr, &offv);
    d->CreateTexture2D(&td, nullptr, &drawn); d->CreateRenderTargetView(drawn, nullptr, &drawnv); d->CreateShaderResourceView(drawn, nullptr, &sDrawn);
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    d->CreateTexture2D(&td, nullptr, &def); d->CreateShaderResourceView(def, nullptr, &sDef);
    td.Usage = D3D11_USAGE_DYNAMIC; td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    d->CreateTexture2D(&td, nullptr, &dyn); d->CreateShaderResourceView(dyn, nullptr, &sDyn);
    ID3D11SamplerState *ss[2];
    D3D11_SAMPLER_DESC smp = {};
    smp.AddressU = smp.AddressV = smp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP; smp.MaxLOD = D3D11_FLOAT32_MAX; smp.ComparisonFunc = D3D11_COMPARISON_NEVER;
    smp.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT; d->CreateSamplerState(&smp, &ss[0]);
    smp.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR; d->CreateSamplerState(&smp, &ss[1]);
    ID3D11BlendState *bs;
    D3D11_BLEND_DESC bd = {};
    bd.RenderTarget[0] = {TRUE, D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD, D3D11_BLEND_ONE, D3D11_BLEND_ZERO, D3D11_BLEND_OP_ADD, 15};
    d->CreateBlendState(&bd, &bs);
    ID3DBlob *b, *e;
    ID3D11VertexShader *vs;
    D3DCompile(kShader, sizeof(kShader) - 1, "s", nullptr, nullptr, "vs", "vs_4_0", 0, 0, &b, &e);
    d->CreateVertexShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &vs);
    ID3D11Query *q; D3D11_QUERY_DESC qd = {D3D11_QUERY_EVENT, 0}; d->CreateQuery(&qd, &q);
    UINT *px = (UINT *)malloc(W * H * 4);
    for (UINT i = 0; i < W * H; ++i) px[i] = 0xff000000u | (i * 2654435761u >> 8);
    const float grey[4] = {0.2f, 0.2f, 0.2f, 1};
    D3D11_VIEWPORT vp = {0, 0, (float)W, (float)H, 0, 1};
    for (const Case &k : kCases) {
        if (argc > 4 && !strstr(k.Name, argv[4])) continue;
        ID3D11PixelShader *ps;
        if (FAILED(D3DCompile(kShader, sizeof(kShader) - 1, "s", nullptr, nullptr, k.Ps, "ps_4_0", 0, 0, &b, &e))) { fprintf(out, "FAIL shader\n"); return 1; }
        d->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &ps);
        double gpu = 0, up = 0; int n = 0;
        for (int f = 0; f < 80; ++f) {
            double t0 = Now();
            if (k.Tex == Dynamic) {
                D3D11_MAPPED_SUBRESOURCE m;
                c->Map(dyn, 0, D3D11_MAP_WRITE_DISCARD, 0, &m);
                for (UINT y = 0; y < H; ++y) memcpy((char *)m.pData + y * m.RowPitch, px + y * W, W * 4);
                c->Unmap(dyn, 0);
            } else if (k.Tex == Default && strcmp(k.Ps, "psflat")) c->UpdateSubresource(def, 0, nullptr, px, W * 4, 0);
            else if (k.Tex == Drawn) {
                c->ClearRenderTargetView(drawnv, grey); c->Flush(); c->End(q);
                while (c->GetData(q, nullptr, 0, 0) == S_FALSE) YieldProcessor();
            }
            const double t1 = Now();
            ID3D11RenderTargetView *rt = k.Window ? bbv : offv;
            c->OMSetRenderTargets(1, &rt, nullptr);
            if (k.Clear) c->ClearRenderTargetView(rt, grey);
            c->RSSetViewports(1, &vp);
            c->OMSetBlendState(k.Blend ? bs : nullptr, nullptr, ~0u);
            c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            c->VSSetShader(vs, nullptr, 0); c->PSSetShader(ps, nullptr, 0);
            ID3D11ShaderResourceView *sv = k.Tex == Dynamic ? sDyn : k.Tex == Default ? sDef : sDrawn;
            c->PSSetShaderResources(0, 1, &sv); c->PSSetSamplers(0, 1, &ss[k.Linear]);
            c->Draw(3, 0);
            c->End(q);
            c->Flush();
            const double t2 = Now();
            while (c->GetData(q, nullptr, 0, 0) == S_FALSE) YieldProcessor();
            const double t3 = Now();
            if (f >= 10) { gpu += t3 - t2; up += t1 - t0; ++n; }
            sv = nullptr; c->PSSetShaderResources(0, 1, &sv);
            if (k.Window) sc->Present(0, 0);
        }
        fprintf(out, "%s  draw %5.2f ms   upload %5.2f ms\n", k.Name, gpu / n, up / n);
        fflush(out);
        ps->Release();
    }
    fprintf(out, "removed reason 0x%08lx\n", d->GetDeviceRemovedReason());
    fclose(out);
    return 0;
}
