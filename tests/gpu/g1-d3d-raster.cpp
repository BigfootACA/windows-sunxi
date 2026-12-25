/* SPDX-License-Identifier: GPL-2.0-or-later */
// g1-d3d-raster: which pixels do triangles cover, against exact integer arithmetic (vertices on the
// 1/256 pixel grid of Direct3D, top-left rule)? Tells how far from an edge a wrong pixel centre is,
// for triangles inside the viewport, across its border, and across a scissor inside a larger viewport.
//
// usage: g1-d3d-raster.exe [ROUNDS (8)] [warp]
//   aarch64-w64-mingw32-clang++ -O1 -static -s -o g1-d3d-raster.exe g1-d3d-raster.cpp -ld3d11 -ldxgi -ld3dcompiler_47 -luuid
#include "g1-d3d-edges.h"
#include <cmath>

static const int kTiles = 16, kSize = 1024, kUnit = 256;
struct Tri { int x[3], y[3]; };   // 1/256 pixel, from the corner of the tile.

static UINT state = 1;
static UINT next() { state ^= state << 13; state ^= state >> 17; state ^= state << 5; return state; }
static int between(int low, int high) { return low + (int)(next() % (UINT)(high - low + 1)); }

// Covered by the rule? *distance is that of the nearest edge line, in pixels.
static bool covers(const Tri &t, int px, int py, double *distance)
{
    const long long x = px * kUnit + kUnit / 2, y = py * kUnit + kUnit / 2;
    const long long area = (long long)(t.x[1] - t.x[0]) * (t.y[2] - t.y[0]) - (long long)(t.y[1] - t.y[0]) * (t.x[2] - t.x[0]);
    bool in = area != 0;
    *distance = 1e9;
    for (int i = 0; i < 3; ++i) {
        int a = i, b = (i + 1) % 3;
        if (area < 0) std::swap(a, b);   // Clockwise on the screen.
        const long long dx = t.x[b] - t.x[a], dy = t.y[b] - t.y[a], e = dx * (y - t.y[a]) - dy * (x - t.x[a]);
        if (dx || dy) *distance = std::min(*distance, std::fabs((double)e) / std::sqrt((double)(dx * dx + dy * dy)) / kUnit);
        in = in && (e > 0 || (e == 0 && (dy < 0 || (dy == 0 && dx > 0))));
    }
    return in;
}

static bool test(Gpu &g, const char *name, int outside, int grid, bool whole, unsigned rounds)
{
    Scene s(g, "float4 vs(float2 p : P) : SV_Position { return float4(p, 0.5, 1); }\nfloat4 ps() : SV_Target { return 1; }\n");
    ID3DBlob *code = g.compile("float4 vs(float2 p : P) : SV_Position { return float4(p, 0.5, 1); }\n", "vs", "vs_5_0");
    const D3D11_INPUT_ELEMENT_DESC element = {"P", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0};
    ID3D11InputLayout *layout = nullptr;
    if (code) g.hr(g.dev->CreateInputLayout(&element, 1, code->GetBufferPointer(), code->GetBufferSize(), &layout), "layout");
    ID3D11Texture2D *t = g.tex(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET, kSize, kSize);
    ID3D11RenderTargetView *v = g.rtv(t);
    D3D11_RASTERIZER_DESC rd = {};
    rd.FillMode = D3D11_FILL_SOLID; rd.CullMode = D3D11_CULL_NONE; rd.DepthClipEnable = TRUE; rd.ScissorEnable = whole;
    ID3D11RasterizerState *rs = nullptr;
    g.hr(g.dev->CreateRasterizerState(&rd, &rs), "rasterizer");
    if (!g.error.empty()) { std::printf("FAIL %s: %s\n", name, g.error.c_str()); return false; }
    unsigned long long pixels = 0, wrong = 0, ties = 0, wrongTies = 0, triangles = 0, bad = 0;
    double worst = 0;
    for (unsigned r = 0; r < rounds; ++r) {
        std::vector<Tri> tris;
        std::vector<float> data;
        for (int k = 0; k < kTiles * kTiles; ++k) {
            const int c = k % kTiles, l = k / kTiles;
            Tri n;
            for (int i = 0; i < 3; ++i) {
                n.x[i] = between(-outside * grid, (64 + outside) * grid) * (kUnit / grid);
                n.y[i] = between(-outside * grid, (64 + outside) * grid) * (kUnit / grid);
                const float w = whole ? kSize / 2 : 32, px = n.x[i] / (float)kUnit + (whole ? c * 64 : 0), py = n.y[i] / (float)kUnit + (whole ? l * 64 : 0);
                data.push_back(px / w - 1); data.push_back(1 - py / w);
            }
            tris.push_back(n);
        }
        ID3D11Buffer *b = g.buf((UINT)(data.size() * 4), D3D11_BIND_VERTEX_BUFFER, data.data());
        const float black[4] = {};
        g.ctx->ClearRenderTargetView(v, black);
        g.ctx->OMSetRenderTargets(1, &v, nullptr);
        g.ctx->RSSetState(rs);
        g.ctx->IASetInputLayout(layout);
        const UINT stride = 8, zero = 0;
        g.ctx->IASetVertexBuffers(0, 1, &b, &stride, &zero);
        for (int k = 0; k < kTiles * kTiles; ++k) {
            const int x = k % kTiles * 64, y = k / kTiles * 64;
            const D3D11_VIEWPORT port = {(float)(whole ? 0 : x), (float)(whole ? 0 : y), (float)(whole ? kSize : 64), (float)(whole ? kSize : 64), 0, 1};
            const D3D11_RECT box = {x, y, x + 64, y + 64};
            g.ctx->RSSetViewports(1, &port);
            g.ctx->RSSetScissorRects(1, &box);
            g.ctx->Draw(3, k * 3);
        }
        const Bytes got = g.read(t, 4);
        if (b) b->Release();
        if (got.size() != (size_t)kSize * kSize * 4) { std::printf("FAIL %s: read %s\n", name, g.error.c_str()); return false; }
        for (int k = 0; k < kTiles * kTiles; ++k) {
            const int c = k % kTiles, l = k / kTiles;
            // The outer tiles of a whole viewport cross its border as well.
            if (whole && (!c || !l || c == kTiles - 1 || l == kTiles - 1)) continue;
            ++triangles;
            unsigned here = 0;
            for (int y = 0; y < 64; ++y) for (int x = 0; x < 64; ++x) {
                double d;
                const bool want = covers(tris[k], x, y, &d), is = got[((size_t)(l * 64 + y) * kSize + c * 64 + x) * 4] != 0;
                ++pixels; ties += d == 0;
                if (want == is) continue;
                ++here; ++wrong; wrongTies += d == 0; worst = std::max(worst, d);
            }
            bad += here != 0;
        }
    }
    std::printf("%s: %llu triangles, %llu with a wrong pixel; %llu of %llu pixels wrong, %llu of %llu exactly on an edge; farthest %.5f pixel (%.2f/256)\n",
                name, triangles, bad, wrong, pixels, wrongTies, ties, worst, worst * 256);
    if (layout) layout->Release();
    v->Release(); t->Release(); rs->Release();
    return true;
}

int main(int argc, char **argv)
{
    const unsigned rounds = argc > 1 ? std::strtoul(argv[1], nullptr, 0) : 8;
    Gpu g;
    if (!open(&g, argc > 2 && !std::strcmp(argv[2], "warp"))) { std::printf("FAIL: no device\n"); return 2; }
    bool ok = true;
    for (int grid : {256, 16, 2}) {
        char name[80];
        std::snprintf(name, sizeof name, "1/%d inside the viewport", grid);     ok &= test(g, name, 0, grid, false, rounds);
        std::snprintf(name, sizeof name, "1/%d across the viewport", grid);     ok &= test(g, name, 48, grid, false, rounds);
        std::snprintf(name, sizeof name, "1/%d across a scissor", grid);        ok &= test(g, name, 48, grid, true, rounds);
    }
    return !ok;
}
