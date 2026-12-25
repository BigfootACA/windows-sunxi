/* SPDX-License-Identifier: GPL-2.0-or-later */
// Fourth set of the headless D3D11 comparison with WARP (see g1-d3d-edges.cpp): what the tessellator
// generates, all blend factors, depth bias, atomics on textures, compressed formats with random
// blocks, the ways to sample, attributes evaluated by the shader, dynamic linkage.
//
// usage: g1-d3d-edges4.exe [NAME [dump]]
#include "g1-d3d-edges.h"

#define FULL "struct V { float4 p : SV_Position; float2 t : T; };\nV vs(uint id : SV_VertexID) { V v; v.t = float2(id == 1 ? 2 : 0, id == 2 ? 2 : 0); v.p = float4(v.t.x * 2 - 1, 1 - v.t.y * 2, 0.5, 1); return v; }\n"

static UINT randomBits(UINT &seed) { seed ^= seed << 13; seed ^= seed >> 17; return seed ^= seed << 5; }

static ID3D11SamplerState *sampler(Gpu &g, D3D11_FILTER f, D3D11_TEXTURE_ADDRESS_MODE m = D3D11_TEXTURE_ADDRESS_WRAP, UINT anisotropy = 1, D3D11_COMPARISON_FUNC c = D3D11_COMPARISON_NEVER)
{
    const D3D11_SAMPLER_DESC d = {f, m, m, m, 0, anisotropy, c, {0, 0, 0, 0}, 0, 1000};
    ID3D11SamplerState *s = nullptr;
    g.hr(g.dev->CreateSamplerState(&d, &s), "sampler");
    return s;
}

// The points, lines or triangles of patches with these factors: the domain locations, in order.
enum Domain { Tri, Quad, Line };
static Bytes generated(Gpu &g, Domain domain, const char *partitioning, const char *topology, const char *extra = "")
{
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float factors[][8] = {{1, 1, 1, 1, 1, 1}, {2, 3, 4, 5, 6, 7}, {3.7f, 5.2f, 1.1f, 2.5f, 4.4f, 1.9f}, {1, 1, 1, 1, 9, 2}, {8, 1, 5, 3, 1, 1}, {0.3f, 0.6f, 0.2f, 0.9f, 0.5f, 0.1f},
        {17.3f, 12, 9.01f, 33, 20.6f, 15.5f}, {64, 64, 64, 64, 64, 64}, {100, 70, 65, 63.5f, 80, 62.5f}, {0, 3, 3, 3, 3, 3}, {3, -2, 3, 3, 3, 3}, {3, 3, nan, 3, 3, 3}, {3, 3, 3, 3, 0, 3}, {3, 3, 3, 3, -5, nan}, {2.0001f, 1.9999f, 3.0001f, 2.9999f, 4.0001f, 3.9999f}};
    const bool point = !std::strcmp(topology, "point"), line = !std::strcmp(topology, "line");
    const char *const kind = domain == Tri ? "tri" : domain == Quad ? "quad" : "isoline", *const at = domain == Tri ? "float3" : "float2";
    const std::string n = point ? "1" : line ? "2" : "3";
    const std::string src = std::string("cbuffer C : register(b0) { float4 e; float4 i; };\nstruct P { float4 p : P; };\nP vs(uint id : SV_VertexID) { P v; v.p = id; return v; }\nstruct F {") +
        (domain == Tri ? " float e[3] : SV_TessFactor; float i : SV_InsideTessFactor; };\nF pc() { F f; f.e[0] = e.x; f.e[1] = e.y; f.e[2] = e.z; f.i = i.x; return f; }\n" :
         domain == Quad ? " float e[4] : SV_TessFactor; float i[2] : SV_InsideTessFactor; };\nF pc() { F f; f.e[0] = e.x; f.e[1] = e.y; f.e[2] = e.z; f.e[3] = e.w; f.i[0] = i.x; f.i[1] = i.y; return f; }\n" :
         " float e[2] : SV_TessFactor; };\nF pc() { F f; f.e[0] = e.x; f.e[1] = e.y; return f; }\n") +
        "[domain(\"" + kind + "\")] [partitioning(\"" + partitioning + "\")] [outputtopology(\"" + topology + "\")] [outputcontrolpoints(1)] [patchconstantfunc(\"pc\")] " + extra + " P hs(InputPatch<P, 1> q, uint i : SV_OutputControlPointID) { return q[i]; }\n"
        "struct D { float3 l : L; };\n[domain(\"" + kind + "\")] D ds(F f, " + at + " b : SV_DomainLocation, const OutputPatch<P, 1> q) { D d; d.l = " + (domain == Tri ? "b" : "float3(b, q[0].p.x)") + "; return d; }\n"
        "[maxvertexcount(" + n + ")] void gs(" + (point ? "point" : line ? "line" : "triangle") + " D q[" + n + "], inout " + (point ? "Point" : line ? "Line" : "Triangle") + "Stream<D> o) { for (uint i = 0; i < " + n + "; ++i) o.Append(q[i]); }\n";
    ID3DBlob *v = g.compile(src.c_str(), "vs", "vs_5_0"), *h = g.compile(src.c_str(), "hs", "hs_5_0"), *d = g.compile(src.c_str(), "ds", "ds_5_0"), *s = g.compile(src.c_str(), "gs", "gs_5_0");
    ID3D11VertexShader *vs = nullptr;
    ID3D11HullShader *hs = nullptr;
    ID3D11DomainShader *ds = nullptr;
    ID3D11GeometryShader *gs = nullptr;
    const D3D11_SO_DECLARATION_ENTRY e = {0, "L", 0, 0, 3, 0};
    const UINT stride = 12, zero = 0, bytes = 700000;
    if (!v || !h || !d || !s || !g.hr(g.dev->CreateVertexShader(v->GetBufferPointer(), v->GetBufferSize(), nullptr, &vs), "vs") ||
        !g.hr(g.dev->CreateHullShader(h->GetBufferPointer(), h->GetBufferSize(), nullptr, &hs), "hs") || !g.hr(g.dev->CreateDomainShader(d->GetBufferPointer(), d->GetBufferSize(), nullptr, &ds), "ds") ||
        !g.hr(g.dev->CreateGeometryShaderWithStreamOutput(s->GetBufferPointer(), s->GetBufferSize(), &e, 1, &stride, 1, D3D11_SO_NO_RASTERIZED_STREAM, nullptr, &gs), "gs")) return Bytes();
    ID3D11Texture2D *t = g.tex(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET);
    ID3D11RenderTargetView *rt = g.rtv(t);
    g.ctx->OMSetRenderTargets(1, &rt, nullptr);
    g.viewport(0, 0, N, N);
    g.ctx->VSSetShader(vs, nullptr, 0);
    g.ctx->HSSetShader(hs, nullptr, 0);
    g.ctx->DSSetShader(ds, nullptr, 0);
    g.ctx->GSSetShader(gs, nullptr, 0);
    g.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST);
    ID3D11Buffer *o = g.buf(bytes, D3D11_BIND_STREAM_OUTPUT | D3D11_BIND_VERTEX_BUFFER, std::vector<char>(bytes).data());
    const D3D11_QUERY_DESC qd = {D3D11_QUERY_SO_STATISTICS, 0};
    ID3D11Query *q = nullptr;
    if (!g.hr(g.dev->CreateQuery(&qd, &q), "query")) return Bytes();
    Bytes r;
    for (UINT i = 0; i < ARRAYSIZE(factors); ++i) {
        ID3D11Buffer *c = g.buf(32, D3D11_BIND_CONSTANT_BUFFER, factors[i]);
        g.ctx->HSSetConstantBuffers(0, 1, &c);
        g.ctx->SOSetTargets(1, &o, &zero);
        g.ctx->Begin(q);
        g.ctx->Draw(2, 0);
        g.ctx->End(q);
        D3D11_QUERY_DATA_SO_STATISTICS n = {};
        while (g.ctx->GetData(q, &n, sizeof n, 0) == S_FALSE) SwitchToThread();
        append(r, Bytes((unsigned char *)&n.NumPrimitivesWritten, (unsigned char *)&n.NumPrimitivesWritten + 4));
        const Bytes all = g.read(o);
        const size_t used = std::min<size_t>(all.size(), n.NumPrimitivesWritten * (point ? 12 : line ? 24 : 36));
        // Rounded to 1/65536: the last bits of the arithmetic are free.
        for (size_t k = 0; k < used; k += 4) { float f; std::memcpy(&f, &all[k], 4); const int v = (int)std::floor(f * 65536 + 0.5f); r.insert(r.end(), (const unsigned char *)&v, (const unsigned char *)&v + 4); }
    }
    return r;
}
#define GENERATED(name, ...) CASE(2, name) { return generated(g, __VA_ARGS__); }}

// 32 control points in, 5 out, constants for each patch, two instances, a base vertex.
static Bytes patches(Gpu &g)
{
    static const char k[] = "struct P { float4 p : P; uint n : N; };\nP vs(uint id : SV_VertexID, uint j : SV_InstanceID) { P v; v.p = float4(id % 8, id / 8 % 8, id / 64, j); v.n = id; return v; }\n"
        "struct F { float e[4] : SV_TessFactor; float i[2] : SV_InsideTessFactor; float4 a : A; uint n : N; };\n"
        "F pc(InputPatch<P, 32> q, const OutputPatch<P, 5> r, uint n : SV_PrimitiveID) { F f; f.e[0] = f.e[1] = f.e[2] = f.e[3] = 1 + n; f.i[0] = f.i[1] = 2; f.a = 0; for (uint i = 0; i < 32; ++i) f.a += q[i].p * (i + 1); f.a += r[4].p; f.n = n; return f; }\n"
        "[domain(\"quad\")] [partitioning(\"integer\")] [outputtopology(\"triangle_cw\")] [outputcontrolpoints(5)] [patchconstantfunc(\"pc\")] P hs(InputPatch<P, 32> q, uint i : SV_OutputControlPointID, uint n : SV_PrimitiveID) { P v; v.p = q[i * 6].p + q[31 - i].p * 0.25; v.n = n * 16 + i; return v; }\n"
        "struct D { float4 p : SV_Position; float4 c : C; };\n[domain(\"quad\")] D ds(F f, float2 b : SV_DomainLocation, const OutputPatch<P, 5> q, uint n : SV_PrimitiveID) { D d; float2 at = float2((n * 2 + q[0].p.w) * 16, q[4].n) + b * 15;\n"
        "  d.p = float4(at.x / 32 - 1, 1 - at.y / 32, 0.5, 1); d.c = float4(f.a.x / 4096, f.a.y / 4096, (q[1].p.x + q[2].p.y + q[3].p.z) / 32, (f.n + q[2].n) / 64.0); return d; }\n"
        "float4 ps(D d) : SV_Target { return d.c; }\n";
    Scene s(g, k);
    ID3DBlob *h = g.compile(k, "hs", "hs_5_0"), *d = g.compile(k, "ds", "ds_5_0");
    ID3D11HullShader *hs = nullptr;
    ID3D11DomainShader *ds = nullptr;
    if (!h || !d || !g.hr(g.dev->CreateHullShader(h->GetBufferPointer(), h->GetBufferSize(), nullptr, &hs), "hs") || !g.hr(g.dev->CreateDomainShader(d->GetBufferPointer(), d->GetBufferSize(), nullptr, &ds), "ds")) return Bytes();
    g.ctx->HSSetShader(hs, nullptr, 0);
    g.ctx->DSSetShader(ds, nullptr, 0);
    g.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_32_CONTROL_POINT_PATCHLIST);
    std::vector<WORD> index(70);
    for (UINT i = 0; i < 70; ++i) index[i] = (WORD)(i * 7 % 64);
    g.ctx->IASetIndexBuffer(g.buf(140, D3D11_BIND_INDEX_BUFFER, index.data()), DXGI_FORMAT_R16_UINT, 0);
    g.ctx->DrawIndexedInstanced(67, 2, 2, 3, 0);
    return g.read(s.t, 4);
}

// Every pair of blend factors with one operation, or every operation: one state for each 2x2 cell.
static Bytes blends(Gpu &g, bool operations, bool dual, DXGI_FORMAT format, UINT bytes)
{
    const std::string src = std::string("struct V { float4 p : SV_Position; };\nV vs(uint id : SV_VertexID) { V v; v.p = float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0.5, 1); return v; }\n") +
        (dual ? "struct O { float4 a : SV_Target0; float4 b : SV_Target1; };\nO ps(V v) { O o; o.a = float4(0.8, 0.3, 0.55, 0.65); o.b = float4(0.1, 0.9, 0.45, 0.35); return o; }\n" : "float4 ps(V v) : SV_Target { return float4(0.8, 0.3, 0.55, 0.65); }\n");
    Scene s(g, src.c_str(), format);
    static const D3D11_BLEND color[] = {D3D11_BLEND_ZERO, D3D11_BLEND_ONE, D3D11_BLEND_SRC_COLOR, D3D11_BLEND_INV_SRC_COLOR, D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_DEST_ALPHA, D3D11_BLEND_INV_DEST_ALPHA,
        D3D11_BLEND_DEST_COLOR, D3D11_BLEND_INV_DEST_COLOR, D3D11_BLEND_SRC_ALPHA_SAT, D3D11_BLEND_BLEND_FACTOR, D3D11_BLEND_INV_BLEND_FACTOR, D3D11_BLEND_SRC1_COLOR, D3D11_BLEND_INV_SRC1_COLOR, D3D11_BLEND_SRC1_ALPHA, D3D11_BLEND_INV_SRC1_ALPHA};
    static const D3D11_BLEND alpha[] = {D3D11_BLEND_ZERO, D3D11_BLEND_ONE, D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_DEST_ALPHA, D3D11_BLEND_INV_DEST_ALPHA, D3D11_BLEND_SRC_ALPHA_SAT, D3D11_BLEND_BLEND_FACTOR, D3D11_BLEND_INV_BLEND_FACTOR, D3D11_BLEND_SRC1_ALPHA, D3D11_BLEND_INV_SRC1_ALPHA};
    const UINT n = dual ? 17 : 13, m = dual ? 11 : 9;
    g.raster(D3D11_CULL_NONE, TRUE);
    for (UINT i = 0; i < n * n; ++i) {
        D3D11_BLEND_DESC d = {};
        D3D11_RENDER_TARGET_BLEND_DESC &b = d.RenderTarget[0];
        b.BlendEnable = TRUE; b.RenderTargetWriteMask = 15;
        b.SrcBlend = color[i % n]; b.DestBlend = color[i / n]; b.BlendOp = operations ? (D3D11_BLEND_OP)(1 + i % (dual ? 3 : 5)) : D3D11_BLEND_OP_ADD;
        b.SrcBlendAlpha = alpha[i % m]; b.DestBlendAlpha = alpha[i / m % m]; b.BlendOpAlpha = operations ? (D3D11_BLEND_OP)(1 + i / 5 % (dual ? 3 : 5)) : D3D11_BLEND_OP_ADD;
        ID3D11BlendState *state = nullptr;
        if (!g.hr(g.dev->CreateBlendState(&d, &state), "blend state")) return Bytes();
        const float factor[4] = {0.25f, 0.5f, 0.75f, 0.4f};
        g.ctx->OMSetBlendState(state, factor, ~0u);
        const LONG x = i % 32 * 2, y = i / 32 * 2;
        const D3D11_RECT r = {x, y, x + 2, y + 2};
        g.ctx->RSSetScissorRects(1, &r);
        g.ctx->Draw(3, 0);
        state->Release();
    }
    g.ctx->OMSetBlendState(nullptr, nullptr, ~0u);
    return g.read(s.t, bytes);
}

// A sloped triangle with bias, its depth as a color.
static Bytes biased(Gpu &g, DXGI_FORMAT texture, DXGI_FORMAT depth, DXGI_FORMAT view)
{
    static const char k[] = "float4 vs(uint id : SV_VertexID) : SV_Position { return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, id == 1 ? 0.7 : id == 2 ? 0.5 : 0.3, 1); }\nfloat4 ps() : SV_Target { return 1; }\n";
    static const char show[] = FULL "Texture2D<float> z : register(t0);\nfloat4 ps(V v) : SV_Target { float d = z.Load(int3(v.p.xy, 0)); return float4(d, frac(d * 16), 0, 1); }\n";
    Bytes r;
    static const struct { INT bias; float clamp, slope; } b[] = {{0, 0, 0}, {20000, 0, 0}, {-20000, 0, 0}, {0, 0, 4}, {0, 0, -4}, {3000000, 0.01f, 8}, {-3000000, -0.02f, -8}, {100, 0, 1}, {0x7fffffff, 0, 0}};
    for (const auto &e : b) {
        Scene s(g, k);
        ID3D11Texture2D *t = g.tex(texture, D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE);
        D3D11_DEPTH_STENCIL_VIEW_DESC dd = {depth, D3D11_DSV_DIMENSION_TEXTURE2D, 0, {}};
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {view, D3D11_SRV_DIMENSION_TEXTURE2D, {}};
        sd.Texture2D.MipLevels = 1;
        ID3D11DepthStencilView *z = g.dsv(t, &dd);
        ID3D11ShaderResourceView *v = g.srv(t, &sd), *none = nullptr;
        if (!z || !v) return Bytes();
        g.ctx->ClearDepthStencilView(z, D3D11_CLEAR_DEPTH, 1, 0);
        g.ctx->OMSetRenderTargets(1, &s.v, z);
        g.depth(TRUE, D3D11_COMPARISON_LESS);
        D3D11_RASTERIZER_DESC d = {};
        d.FillMode = D3D11_FILL_SOLID; d.CullMode = D3D11_CULL_NONE; d.DepthClipEnable = TRUE;
        d.DepthBias = e.bias; d.DepthBiasClamp = e.clamp; d.SlopeScaledDepthBias = e.slope;
        ID3D11RasterizerState *rs = nullptr;
        if (!g.hr(g.dev->CreateRasterizerState(&d, &rs), "raster state")) return Bytes();
        g.ctx->RSSetState(rs);
        g.ctx->Draw(3, 0);
        g.raster(D3D11_CULL_NONE, FALSE);
        g.depth(FALSE, D3D11_COMPARISON_ALWAYS);
        g.ctx->OMSetRenderTargets(1, &s.v, nullptr);
        g.ctx->VSSetShader(g.vs(show), nullptr, 0);
        g.ctx->PSSetShader(g.ps(show), nullptr, 0);
        g.ctx->PSSetShaderResources(0, 1, &v);
        g.ctx->Draw(3, 0);
        g.ctx->PSSetShaderResources(0, 1, &none);
        append(r, g.read(s.t, 4));
    }
    return r;
}

// Bias of triangles drawn as lines, and of lines and points, which have none: what passes a depth test against a plane.
static Bytes biasedLines(Gpu &g, D3D11_PRIMITIVE_TOPOLOGY topology, D3D11_FILL_MODE fill)
{
    static const char k[] = "struct V { float4 p : SV_Position; };\nV vs(uint id : SV_VertexID, uint n : SV_InstanceID) { V v; float2 at = float2(n % 4, n / 4) * 16 + 1.5 + float2(id == 1, id == 2) * 12; v.p = float4(at.x / 32 - 1, 1 - at.y / 32, 0.5 + (n - 7.5) / 1000.0, 1); return v; }\nfloat4 ps(V v) : SV_Target { return 1; }\n";
    Scene s(g, k);
    g.ctx->ClearRenderTargetView(s.v, kBlack);
    ID3D11DepthStencilView *z = g.dsv(g.tex(DXGI_FORMAT_D24_UNORM_S8_UINT, D3D11_BIND_DEPTH_STENCIL));
    if (!z) return Bytes();
    g.ctx->ClearDepthStencilView(z, D3D11_CLEAR_DEPTH, 0.5f, 0);
    g.ctx->OMSetRenderTargets(1, &s.v, z);
    g.depth(TRUE, D3D11_COMPARISON_LESS);
    D3D11_RASTERIZER_DESC d = {};
    d.FillMode = fill; d.CullMode = D3D11_CULL_NONE; d.DepthClipEnable = TRUE; d.DepthBias = -67109;   // 4 / 1000
    ID3D11RasterizerState *r = nullptr;
    if (!g.hr(g.dev->CreateRasterizerState(&d, &r), "raster state")) return Bytes();
    g.ctx->RSSetState(r);
    g.ctx->IASetPrimitiveTopology(topology);
    g.ctx->DrawInstanced(topology == D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST ? 3 : topology == D3D11_PRIMITIVE_TOPOLOGY_LINELIST ? 2 : 1, 16, 0, 0);
    const Bytes p = g.read(s.t, 4);
    Bytes cells(16);
    for (size_t i = 0; i < p.size() / 4; ++i) cells[i / N / 16 * 4 + i % N / 16] |= p[i * 4];
    return cells;
}

// Random blocks of a compressed format, decoded by Load.
static Bytes decoded(Gpu &g, DXGI_FORMAT f, UINT block, bool wide)
{
    UINT seed = 0x1234567 + f;
    std::vector<UINT> data(64 * 64 * block / 4);
    for (UINT &v : data) v = randomBits(seed);
    // Every mode of BC6H and BC7 gets blocks: the low bits of the first word choose it.
    for (UINT i = 0; block == 16 && i < 64 * 64; ++i) data[i * 4] = f == DXGI_FORMAT_BC7_UNORM ? (data[i * 4] & ~0xffu) | 1u << i % 9 | (data[i * 4] & (0xfeu << i % 9) & 0xff) : (data[i * 4] & ~31u) | i % 32;
    const D3D11_SUBRESOURCE_DATA init = {data.data(), 64 * block, 0};
    ID3D11ShaderResourceView *v = g.srv(g.tex(f, D3D11_BIND_SHADER_RESOURCE, 256, 256, 1, 1, 1, 0, &init));
    if (!v) return Bytes();
    const bool sign = f == DXGI_FORMAT_BC4_SNORM || f == DXGI_FORMAT_BC5_SNORM;
    const std::string k = std::string(FULL "Texture2D t : register(t0);\nfloat4 ps(V v) : SV_Target { float4 c = t.Load(int3(v.p.xy, 0)); return ") + (sign ? "c * 0.5 + 0.5" : "c == 0 ? 0 : c") + "; }\n";
    Scene s(g, k.c_str());
    ID3D11Texture2D *o = g.tex(wide ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET, 256, 256);
    ID3D11RenderTargetView *rt = g.rtv(o);
    g.ctx->OMSetRenderTargets(1, &rt, nullptr);
    g.viewport(0, 0, 256, 256);
    g.ctx->PSSetShaderResources(0, 1, &v);
    g.ctx->Draw(3, 0);
    return g.read(o, wide ? 8 : 4);
}

static ID3D11Texture2D *noise(Gpu &g, UINT size, UINT mips, UINT layers, UINT misc = 0)
{
    std::vector<std::vector<UINT>> p;
    std::vector<D3D11_SUBRESOURCE_DATA> s;
    for (UINT l = 0; l < layers; ++l)
        for (UINT m = 0; m < mips; ++m) {
            const UINT w = std::max(size >> m, 1u);
            std::vector<UINT> v(w * w);
            // Smooth, so that the precision of the filter weights matters little.
            for (UINT i = 0; i < w * w; ++i) v[i] = (UINT)(127.5 + 127 * std::sin(i % w * 6.2831853 / w)) | (UINT)(127.5 + 127 * std::sin(i / w * 6.2831853 / w)) << 8 | (l * 40 + 7) << 16 | (255 - m * 40) << 24;
            p.push_back(v);
        }
    for (UINT i = 0; i < p.size(); ++i) s.push_back({p[i].data(), std::max(size >> i % mips, 1u) * 4, 0});
    return g.tex(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, size, size, mips, layers, 1, misc, s.data());
}
static Bytes sampled(Gpu &g, const char *declaration, const char *expression, ID3D11Texture2D *t, ID3D11SamplerState *q, const D3D11_SHADER_RESOURCE_VIEW_DESC *d = nullptr)
{
    const std::string src = std::string(FULL) + declaration + "float4 ps(V v) : SV_Target { float2 c = v.t; return " + expression + "; }\n";
    Scene s(g, src.c_str());
    ID3D11ShaderResourceView *v = g.srv(t, d);
    if (!v || !q) return Bytes();
    g.ctx->PSSetShaderResources(0, 1, &v);
    g.ctx->PSSetSamplers(0, 1, &q);
    g.ctx->Draw(3, 0);
    return g.read(s.t, 4);
}
#define SAMPLED(tolerance, name, filter, expression) CASE(tolerance, name) { return sampled(g, "Texture2D t : register(t0); SamplerState s : register(s0);\n", expression, noise(g, 32, 6, 1), sampler(g, filter)); }}

// A compute shader that works on a texture; the texture and a buffer are the result.
static Bytes stored(Gpu &g, const char *src, DXGI_FORMAT f, UINT layers, UINT groups)
{
    ID3D11Texture2D *t = g.tex(f, D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE, 16, 16, 1, layers);
    ID3D11Buffer *b = g.buf(4096, D3D11_BIND_UNORDERED_ACCESS, nullptr, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 4);
    ID3D11UnorderedAccessView *u[2] = {g.uav(t), g.uav(b)};
    if (!u[0] || !u[1]) return Bytes();
    const UINT start[4] = {100, 0, 0, 0}, zero[4] = {};
    g.ctx->ClearUnorderedAccessViewUint(u[0], start);
    g.ctx->ClearUnorderedAccessViewUint(u[1], zero);
    g.ctx->CSSetShader(g.cs(src), nullptr, 0);
    g.ctx->CSSetUnorderedAccessViews(0, 2, u, nullptr);
    g.ctx->Dispatch(groups, 1, 1);
    Bytes r;
    for (UINT l = 0; l < layers; ++l) append(r, g.read(t, 4, l));
    append(r, g.read(b));
    return r;
}

static const Case kCases[] = {
GENERATED("triangles, integer", Tri, "integer", "triangle_cw"),
GENERATED("triangles, powers of two", Tri, "pow2", "triangle_cw"),
GENERATED("triangles, fractional even", Tri, "fractional_even", "triangle_ccw"),
GENERATED("triangles, fractional odd", Tri, "fractional_odd", "triangle_cw"),
GENERATED("triangles, points", Tri, "integer", "point"),
GENERATED("triangles, at most 15", Tri, "fractional_odd", "triangle_cw", "[maxtessfactor(15)]"),
GENERATED("quads, integer", Quad, "integer", "triangle_cw"),
GENERATED("quads, powers of two", Quad, "pow2", "triangle_ccw"),
GENERATED("quads, fractional even", Quad, "fractional_even", "triangle_cw"),
GENERATED("quads, fractional odd", Quad, "fractional_odd", "triangle_ccw"),
GENERATED("quads, points", Quad, "fractional_even", "point"),
GENERATED("quads, at most 10", Quad, "fractional_even", "triangle_cw", "[maxtessfactor(10)]"),
GENERATED("lines, integer", Line, "integer", "line"),
GENERATED("lines, fractional even", Line, "fractional_even", "line"),
GENERATED("lines, fractional odd", Line, "fractional_odd", "line"),
GENERATED("lines, points", Line, "integer", "point"),
CASE(2, "patches of 32 points") { return patches(g); }},
CASE(1, "blend factors") { return blends(g, false, false, DXGI_FORMAT_R8G8B8A8_UNORM, 4); }},
CASE(1, "blend operations") { return blends(g, true, false, DXGI_FORMAT_R8G8B8A8_UNORM, 4); }},
CASE(1, "blend factors, two sources") { return blends(g, false, true, DXGI_FORMAT_R8G8B8A8_UNORM, 4); }},
CASE(1, "blend operations, two sources") { return blends(g, true, true, DXGI_FORMAT_R8G8B8A8_UNORM, 4); }},
CASE(3, "blend operations, BGRA8 sRGB") { return blends(g, true, false, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, 4); }},
CASE(1, "blend operations, BGRX8") { Bytes r = blends(g, true, false, DXGI_FORMAT_B8G8R8X8_UNORM, 4); for (size_t i = 3; i < r.size(); i += 4) r[i] = 0; return r; }},   // What X holds is free.
CASE(1, "blend operations, R8") { return blends(g, true, false, DXGI_FORMAT_R8_UNORM, 1); }},
CASE(1, "blend operations, SNORM8") { return blends(g, true, false, DXGI_FORMAT_R8G8B8A8_SNORM, 4); }},
CASE(2, "depth bias, D16") { return biased(g, DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_D16_UNORM, DXGI_FORMAT_R16_UNORM); }},
CASE(2, "depth bias, D24S8") { return biased(g, DXGI_FORMAT_R24G8_TYPELESS, DXGI_FORMAT_D24_UNORM_S8_UINT, DXGI_FORMAT_R24_UNORM_X8_TYPELESS); }},
CASE(2, "depth bias, D32") { return biased(g, DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_D32_FLOAT, DXGI_FORMAT_R32_FLOAT); }},
CASE(0, "depth bias, triangles") { return biasedLines(g, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST, D3D11_FILL_SOLID); }},
CASE(0, "depth bias, wireframe") { return biasedLines(g, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST, D3D11_FILL_WIREFRAME); }},
CASE(0, "depth bias, lines") { return biasedLines(g, D3D11_PRIMITIVE_TOPOLOGY_LINELIST, D3D11_FILL_SOLID); }},
CASE(0, "depth bias, points") { return biasedLines(g, D3D11_PRIMITIVE_TOPOLOGY_POINTLIST, D3D11_FILL_SOLID); }},
CASE(1, "BC1") { return decoded(g, DXGI_FORMAT_BC1_UNORM, 8, false); }},
CASE(1, "BC2") { return decoded(g, DXGI_FORMAT_BC2_UNORM, 16, false); }},
CASE(1, "BC3") { return decoded(g, DXGI_FORMAT_BC3_UNORM, 16, false); }},
CASE(1, "BC4") { return decoded(g, DXGI_FORMAT_BC4_UNORM, 8, false); }},
CASE(2, "BC4, signed") { return decoded(g, DXGI_FORMAT_BC4_SNORM, 8, false); }},
CASE(1, "BC5") { return decoded(g, DXGI_FORMAT_BC5_UNORM, 16, false); }},
CASE(2, "BC5, signed") { return decoded(g, DXGI_FORMAT_BC5_SNORM, 16, false); }},
CASE(1, "BC6H") { return decoded(g, DXGI_FORMAT_BC6H_UF16, 16, true); }},
CASE(1, "BC6H, signed") { return decoded(g, DXGI_FORMAT_BC6H_SF16, 16, true); }},
CASE(1, "BC7") { return decoded(g, DXGI_FORMAT_BC7_UNORM, 16, false); }},
SAMPLED(3, "sample with an offset", D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT, "t.Sample(s, c, int2(3, -5))"),
SAMPLED(10, "sample with gradients", D3D11_FILTER_MIN_MAG_MIP_LINEAR, "t.SampleGrad(s, c, float2(c.y * 0.3, 0), float2(0, c.x * 0.1), int2(-8, 7))"),
SAMPLED(3, "sample with a bias", D3D11_FILTER_MIN_MAG_MIP_LINEAR, "t.SampleBias(s, c, c.x * 4 - 1)"),
SAMPLED(3, "sample a level", D3D11_FILTER_MIN_MAG_MIP_LINEAR, "t.SampleLevel(s, c, c.y * 7 - 1)"),
SAMPLED(3, "levels of detail calculated", D3D11_FILTER_MIN_MAG_MIP_LINEAR, "float4(t.CalculateLevelOfDetail(s, c * c * 9), t.CalculateLevelOfDetailUnclamped(s, c * c * 9) + 4, t.CalculateLevelOfDetailUnclamped(s, c * 0.05) + 9, 0) / 16"),
SAMPLED(3, "load with an offset", D3D11_FILTER_MIN_MAG_MIP_POINT, "t.Load(int3(c * 40 - 4, 0), int2(2, 1))"),
CASE(24, "anisotropic filter") { return sampled(g, "Texture2D t : register(t0); SamplerState s : register(s0);\n", "t.Sample(s, float2(c.x * 0.5, 3 / (c.y + 0.1)))", noise(g, 64, 7, 1), sampler(g, D3D11_FILTER_ANISOTROPIC, D3D11_TEXTURE_ADDRESS_WRAP, 16)); }},
CASE(3, "cube, all directions") { return sampled(g, "TextureCube t : register(t0); SamplerState s : register(s0);\n", "t.Sample(s, float3(cos(c.x * 6.2832) * sin(c.y * 3.1416), cos(c.y * 3.1416), sin(c.x * 6.2832) * sin(c.y * 3.1416)))", noise(g, 32, 1, 6, D3D11_RESOURCE_MISC_TEXTURECUBE), sampler(g, D3D11_FILTER_MIN_MAG_MIP_LINEAR)); }},
CASE(3, "cube, close to edges and corners") { return sampled(g, "TextureCube t : register(t0); SamplerState s : register(s0);\n", "t.SampleLevel(s, float3(1 + (c.x - 0.5) * 0.1, c.x < 0.5 ? 1 : 0.999, c.y * 2.2 - 1.1), 0)", noise(g, 8, 1, 6, D3D11_RESOURCE_MISC_TEXTURECUBE), sampler(g, D3D11_FILTER_MIN_MAG_MIP_LINEAR)); }},
CASE(3, "gather with offsets of the shader") { return sampled(g, "Texture2D t : register(t0); SamplerState s : register(s0);\n", "t.GatherGreen(s, c, int2(c.x * 60 - 30, c.y * 60 - 30))", noise(g, 32, 1, 1), sampler(g, D3D11_FILTER_MIN_MAG_MIP_POINT)); }},
CASE(3, "gather with four offsets") { return sampled(g, "Texture2D t : register(t0); SamplerState s : register(s0);\n", "t.GatherRed(s, c, int2(0, 5), int2(7, -8), int2(-3, 2), int2(c.x * 9, 1))", noise(g, 32, 1, 1), sampler(g, D3D11_FILTER_MIN_MAG_MIP_POINT)); }},
CASE(3, "array layers that do not exist") { return sampled(g, "Texture2DArray t : register(t0); SamplerState s : register(s0);\n", "t.Sample(s, float3(c, c.y * 9 - 3))", noise(g, 16, 1, 4), sampler(g, D3D11_FILTER_MIN_MAG_MIP_POINT)); }},
CASE(0, "atomics on a texture, unsigned") { return stored(g, "RWTexture2D<uint> t : register(u0); RWStructuredBuffer<uint> o : register(u1);\n[numthreads(16, 16, 1)] void cs(uint3 i : SV_DispatchThreadID) { uint2 p = i.xy / 4; uint n = i.x + i.y * 16, r;\n"
    "  InterlockedAdd(t[p], n); InterlockedMax(t[p + int2(4, 0)], n); InterlockedMin(t[p + int2(8, 0)], n); InterlockedOr(t[p + int2(0, 4)], 1u << n % 32); InterlockedXor(t[p + int2(4, 4)], n * 77); InterlockedAnd(t[p + int2(8, 4)], n | 64);\n"
    "  InterlockedExchange(t[i.xy / 8 * 2 + int2(0, 8)], 5, r); InterlockedCompareExchange(t[int2(i.x, 12)], 100, n / 16 * 0 + 9, r); InterlockedAdd(o[r == 100 ? 0 : 1], 1); InterlockedAdd(t[int2(20, 3)], 1, r); o[2 + n] = r; }\n", DXGI_FORMAT_R32_UINT, 1, 1); }},
CASE(0, "atomics on a texture, signed, array") { return stored(g, "RWTexture2DArray<int> t : register(u0); RWStructuredBuffer<uint> o : register(u1);\n[numthreads(8, 8, 3)] void cs(uint3 i : SV_DispatchThreadID) { int n = (int)(i.x * 8 + i.y) * (i.x & 1 ? -5 : 3); InterlockedMin(t[uint3(i.xy / 2, i.z)], n); InterlockedMax(t[uint3(i.xy / 2 + 4, i.z)], n); InterlockedAdd(t[uint3(8, 8, i.z)], n); }\n", DXGI_FORMAT_R32_SINT, 3, 1); }},
CASE(0, "system values of compute") { return stored(g, "RWTexture2D<uint> t : register(u0); RWStructuredBuffer<uint> o : register(u1);\n[numthreads(3, 2, 5)] void cs(uint3 d : SV_DispatchThreadID, uint3 l : SV_GroupThreadID, uint3 n : SV_GroupID, uint i : SV_GroupIndex) { uint at = n.x * 30 + i; o[at] = d.x | d.y << 8 | d.z << 16 | l.x << 24 | l.y << 26 | l.z << 28; t[uint2(at % 16, at / 16)] = n.x * 1000 + i; }\n", DXGI_FORMAT_R32_UINT, 1, 7); }},
CASE(0, "groupshared structures and barriers") { return stored(g, "RWTexture2D<uint> t : register(u0); RWStructuredBuffer<uint> o : register(u1);\nstruct S { uint a[3]; float2 f; int k; }; groupshared S m[40]; groupshared uint total;\n[numthreads(40, 1, 1)] void cs(uint i : SV_GroupIndex, uint n : SV_GroupID) {\n"
    "  if (i == 0) total = 0; m[i].a[0] = i; m[i].a[i % 2 + 1] = n; m[i].a[2 - i % 2] = 7; m[i].f = float2(i, n) / 4; m[i].k = -(int)i; GroupMemoryBarrierWithGroupSync();\n"
    "  uint j = 39 - i; InterlockedAdd(total, m[j].a[0] + m[j].a[1] * 3 + m[j].a[2] * 5 + (uint)(m[j].f.x * 4 + m[j].f.y * 8) - m[j].k); GroupMemoryBarrierWithGroupSync(); o[n * 40 + i] = total + m[(i * 7) % 40].k; }\n", DXGI_FORMAT_R32_UINT, 1, 5); }},
CASE(0, "append and consume") {
    ID3D11Buffer *b[2];
    ID3D11UnorderedAccessView *u[2];
    std::vector<UINT> init(256);
    for (UINT i = 0; i < 256; ++i) init[i] = i * 3 + 1;
    for (UINT i = 0; i < 2; ++i) {
        b[i] = g.buf(1024, D3D11_BIND_UNORDERED_ACCESS, init.data(), D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 4);
        D3D11_UNORDERED_ACCESS_VIEW_DESC d = {DXGI_FORMAT_UNKNOWN, D3D11_UAV_DIMENSION_BUFFER, {}};
        d.Buffer.NumElements = 256; d.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_APPEND;
        u[i] = g.uav(b[i], &d);
    }
    g.ctx->CSSetShader(g.cs("ConsumeStructuredBuffer<uint> i : register(u0); AppendStructuredBuffer<uint> o : register(u1);\n[numthreads(4, 1, 1)] void cs() { uint v = i.Consume(); if (v % 2) o.Append(v); }\n"), nullptr, 0);
    const UINT counts[2] = {100, 10};
    g.ctx->CSSetUnorderedAccessViews(0, 2, u, counts);
    g.ctx->Dispatch(8, 1, 1);
    g.ctx->Dispatch(9, 1, 1);
    ID3D11Buffer *c = g.buf(16, D3D11_BIND_VERTEX_BUFFER);
    g.ctx->CopyStructureCount(c, 0, u[0]);
    g.ctx->CopyStructureCount(c, 4, u[1]);
    Bytes r = g.read(b[1]), n = g.read(c);
    // The order of what is appended is free.
    std::sort((UINT *)r.data(), (UINT *)r.data() + 256);
    r.insert(r.end(), n.begin(), n.begin() + 8);
    return r; }},
CASE(2, "attributes evaluated by the shader") {
    static const char k[] = "struct V { float4 p : SV_Position; float2 t : T; centroid float2 u : U; nointerpolation float w : W; };\nV vs(uint id : SV_VertexID) { V v; v.t = v.u = float2(id == 1, id == 2); v.w = id; v.p = float4(id == 1 ? 0.890625 : -0.796875, id == 2 ? -0.921875 : 0.859375, 0.5, id == 1 ? 2 : 1); v.p.xy *= v.p.w; return v; }\n"
        "float4 ps(V v) : SV_Target { float2 a = EvaluateAttributeAtSample(v.t, 2), b = EvaluateAttributeSnapped(v.t, int2(-7, 5)), c = EvaluateAttributeCentroid(v.t); return float4(a.x, b.y, c.x, abs(v.u.x - c.x) < 0.01); }\n";
    Scene s(g, k);
    ID3D11Texture2D *t = g.tex(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET, N, N, 1, 1, 4), *o = g.tex(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET);
    ID3D11RenderTargetView *v = g.rtv(t);
    g.ctx->ClearRenderTargetView(v, kBlack);
    g.ctx->OMSetRenderTargets(1, &v, nullptr);
    g.ctx->Draw(3, 0);
    g.ctx->ResolveSubresource(o, 0, t, 0, DXGI_FORMAT_R8G8B8A8_UNORM);
    return g.read(o, 4); }},
CASE(3, "derivatives, fine and coarse") {
    static const char k[] = FULL "float4 ps(V v) : SV_Target { float f = v.t.x * v.t.x * 8 + v.t.y * v.t.x * 5; return float4(ddx_coarse(f), ddy_coarse(f), ddx_fine(f), ddy_fine(f)) * 3; }\n";
    Scene s(g, k); g.ctx->Draw(3, 0); return g.read(s.t, 4); }},
CASE(1, "levels drawn from the level above") {
    static const char k[] = FULL "Texture2D t : register(t0); SamplerState s : register(s0);\nfloat4 ps(V v) : SV_Target { return t.Sample(s, v.t) * 0.9 + 0.05; }\n";
    Scene s(g, k);
    ID3D11Texture2D *t = g.tex(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 64, 64, 7);
    ID3D11SamplerState *q = sampler(g, D3D11_FILTER_MIN_MAG_MIP_LINEAR, D3D11_TEXTURE_ADDRESS_CLAMP);
    ID3D11ShaderResourceView *none = nullptr, *start = g.srv(noise(g, 64, 1, 1));
    g.ctx->PSSetSamplers(0, 1, &q);
    Bytes r;
    for (UINT m = 0; m < 7; ++m) {
        D3D11_RENDER_TARGET_VIEW_DESC d = {DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_RTV_DIMENSION_TEXTURE2D, {}};
        d.Texture2D.MipSlice = m;
        D3D11_SHADER_RESOURCE_VIEW_DESC e = {DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_SRV_DIMENSION_TEXTURE2D, {}};
        e.Texture2D.MostDetailedMip = m - 1; e.Texture2D.MipLevels = 1;
        ID3D11RenderTargetView *v = g.rtv(t, &d);
        ID3D11ShaderResourceView *from = m ? g.srv(t, &e) : start;
        g.ctx->PSSetShaderResources(0, 1, &none);
        g.ctx->OMSetRenderTargets(1, &v, nullptr);
        g.ctx->PSSetShaderResources(0, 1, &from);
        g.viewport(0, 0, (float)(64 >> m), (float)(64 >> m));
        g.ctx->Draw(3, 0);
    }
    for (UINT m = 0; m < 7; ++m) append(r, g.read(t, 4, m));
    return r; }},
CASE(1, "instances from a start instance") {
    static const char k[] = "struct V { float4 p : SV_Position; float4 c : C; };\nV vs(uint id : SV_VertexID, uint n : SV_InstanceID, float4 a : A) { V v; float2 at = float2(n % 4, n / 4) * 16 + float2(id == 1, id == 2) * 14.5; v.p = float4(at.x / 32 - 1, 1 - at.y / 32, 0.5, 1); v.c = a; return v; }\nfloat4 ps(V v) : SV_Target { return v.c; }\n";
    Scene s(g, k);
    const D3D11_INPUT_ELEMENT_DESC e = {"A", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 4, D3D11_INPUT_PER_INSTANCE_DATA, 3};
    ID3DBlob *b = g.compile(k, "vs", "vs_5_0");
    ID3D11InputLayout *l = nullptr;
    if (!b || !g.hr(g.dev->CreateInputLayout(&e, 1, b->GetBufferPointer(), b->GetBufferSize(), &l), "layout")) return Bytes();
    UINT data[64], seed = 99;
    for (UINT &v : data) v = randomBits(seed);
    ID3D11Buffer *v = g.buf(256, D3D11_BIND_VERTEX_BUFFER, data);
    const UINT stride = 8, offset = 8;
    g.ctx->IASetInputLayout(l);
    g.ctx->IASetVertexBuffers(0, 1, &v, &stride, &offset);
    g.ctx->DrawInstanced(3, 13, 0, 5);
    return g.read(s.t, 4); }},
CASE(1, "alpha to coverage") {
    static const char k[] = FULL "float4 ps(V v) : SV_Target { return float4(1, v.t.y, 0, v.t.x < 0.2 ? 0 : v.t.x > 0.8 ? 1 : 0.5); }\n";
    Scene s(g, k);
    ID3D11Texture2D *t = g.tex(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET, N, N, 1, 1, 4), *o = g.tex(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET);
    ID3D11RenderTargetView *v = g.rtv(t);
    D3D11_BLEND_DESC d = {}; d.AlphaToCoverageEnable = TRUE; d.RenderTarget[0].RenderTargetWriteMask = 15;
    ID3D11BlendState *b = nullptr;
    if (!g.hr(g.dev->CreateBlendState(&d, &b), "blend state")) return Bytes();
    g.ctx->ClearRenderTargetView(v, kBlack);
    g.ctx->OMSetRenderTargets(1, &v, nullptr);
    g.ctx->OMSetBlendState(b, nullptr, ~0u);
    g.ctx->Draw(3, 0);
    g.ctx->OMSetBlendState(nullptr, nullptr, ~0u);
    g.ctx->ResolveSubresource(o, 0, t, 0, DXGI_FORMAT_R8G8B8A8_UNORM);
    return g.read(o, 4); }},
};

int main(int argc, char **argv) { return edges_main(argc, argv, kCases, ARRAYSIZE(kCases)); }
