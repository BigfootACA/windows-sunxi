/* SPDX-License-Identifier: GPL-2.0-or-later */
// g1-d3d-edges3.cpp: combinations of stages that touch each other: primitive
// numbers without a geometry shader, clip and cull distances through every
// producer, viewports with early depth tests, strips that are cut, border
// colours of many pairs.
// Usage as g1-d3d-edges.cpp.
#include "g1-d3d-edges.h"

// Vertex k of a triangle in cell n of a 4x4 grid of 16 pixels. No edge meets the centre of a pixel.
#define CELL                                                                                              \
    "float4 cell(uint n, uint k, float z) { float2 p = float2(n % 4, n / 4) * 16 + float2(k == 1, k == 2) * 14.5;\n" \
    "  return float4(p.x / 32 - 1, 1 - p.y / 32, z, 1); }\n"
#define NUMBER "float4 color(uint i) { return float4((i + 1) / 32.0, i & 1, (i >> 1) & 1, 1); }\n"

static ID3D11GeometryShader *gs(Gpu &g, const char *src)
{
    ID3D11GeometryShader *s = nullptr;
    ID3DBlob *b = g.compile(src, "gs", "gs_5_0");
    if (b) g.hr(g.dev->CreateGeometryShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &s), "gs");
    return s;
}

// The code of a vertex shader as a stream output shader that also rasterizes: `floats` of position per vertex.
static ID3D11Buffer *streamOut(Gpu &g, const char *src, bool raster = true)
{
    const D3D11_SO_DECLARATION_ENTRY e = {0, "SV_Position", 0, 0, 4, 0};
    const UINT stride = 16;
    ID3D11GeometryShader *s = nullptr;
    ID3DBlob *b = g.compile(src, "vs", "vs_5_0");
    if (!b || !g.hr(g.dev->CreateGeometryShaderWithStreamOutput(b->GetBufferPointer(), b->GetBufferSize(), &e, 1, &stride, 1, raster ? 0 : D3D11_SO_NO_RASTERIZED_STREAM, nullptr, &s), "stream output")) return nullptr;
    ID3D11Buffer *o = g.buf(48 * 16, D3D11_BIND_STREAM_OUTPUT | D3D11_BIND_VERTEX_BUFFER, std::vector<char>(48 * 16).data());
    const UINT zero = 0;
    g.ctx->GSSetShader(s, nullptr, 0);
    g.ctx->SOSetTargets(1, &o, &zero);
    return o;
}

// Clip and cull distances. An odd cell is cut at a quarter of a pixel, one cell in four is culled.
#define DIST_V "struct V { float4 p : SV_Position; float2 c : SV_ClipDistance; float2 k : SV_CullDistance; nointerpolation float n : N; };\n"
#define DIST_VS                                                                                                 \
    CELL NUMBER DIST_V "V vs(uint id : SV_VertexID) { V v; uint n = id / 3, k = id % 3; v.p = cell(n, k, 0.5); v.n = n;\n" \
    "  v.c = float2(n & 1 ? 6.25 - (k == 1) * 14.5 : 20, 3 + (k == 2) * 5); v.k = float2(1 + k, n % 4 == 2 ? -1 : 2 + k); return v; }\n"
#define DIST_GS "[maxvertexcount(3)] void gs(triangle V q[3], inout TriangleStream<V> o) { for (uint i = 0; i < 3; ++i) o.Append(q[i]); }\n"

static Bytes distances(Gpu &g, const char *src, bool geometry, bool stream)
{
    Scene s(g, src);
    ID3D11Buffer *o = stream ? streamOut(g, src) : nullptr;
    if (geometry) g.ctx->GSSetShader(gs(g, src), nullptr, 0);
    g.ctx->Draw(48, 0);
    Bytes r = g.read(s.t, 4);
    if (stream) append(r, g.read(o));
    return r;
}
#define DISTANCES(name, gs_code, geometry, stream, ps) CASE(2, name) { return distances(g, DIST_VS gs_code ps, geometry, stream); }}
#define PS_NUMBER "float4 ps(V v, uint i : SV_PrimitiveID) : SV_Target { return color(i); }\n"
#define PS_CLIP "float4 ps(V v) : SV_Target { return float4(v.c / 32, v.n / 16, 1); }\n"
#define PS_CULL "float4 ps(V v) : SV_Target { return float4(v.k / 8, v.n / 16, 1); }\n"
#define PS_BOTH "float4 ps(V v) : SV_Target { return float4(v.c / 32, v.k / 8); }\n"
#define PS_NUMBER_CLIP "float4 ps(V v, uint i : SV_PrimitiveID) : SV_Target { return float4(v.c / 32, i / 16.0, 1); }\n"
#define PS_NUMBER_CULL "float4 ps(V v, uint i : SV_PrimitiveID) : SV_Target { return float4(v.k / 8, i / 16.0, 1); }\n"

// Primitives of a strip with cuts in the index buffer: each draws the cell of its number.
static Bytes cuts(Gpu &g, D3D11_PRIMITIVE_TOPOLOGY topology, const char *input)
{
    const std::string src = std::string(CELL NUMBER "struct G { float4 p : SV_Position; nointerpolation float c : C; };\nuint vs(uint id : SV_VertexID) : I { return id; }\n"
        "[maxvertexcount(3)] void gs(") + input + ", uint n : SV_PrimitiveID, inout TriangleStream<G> o) { G v; v.c = (q[0] * 4 + q[1]) / 128.0; for (uint i = 0; i < 3; ++i) { v.p = cell(n, i, 0.5); o.Append(v); } }\n"
        "float4 ps(G v) : SV_Target { return float4(v.c, 0.5, 0, 1); }\n";
    Scene s(g, src.c_str());
    const uint16_t x[24] = {0, 1, 2, 3, 4, 5, 6, 0xffff, 7, 8, 9, 10, 11, 12, 13, 14, 0xffff, 15, 16, 17, 18, 19, 20, 21};
    g.ctx->IASetIndexBuffer(g.buf(sizeof x, D3D11_BIND_INDEX_BUFFER, x), DXGI_FORMAT_R16_UINT, 0);
    g.ctx->IASetPrimitiveTopology(topology);
    g.ctx->GSSetShader(gs(g, src.c_str()), nullptr, 0);
    g.ctx->DrawIndexed(24, 0, 0);
    return g.read(s.t, 4);
}

// Two viewports or two layers: what is drawn into the one must not hide or count in the other.
static Bytes early(Gpu &g, bool layers, const char *attribute, bool stream = false)
{
    const std::string src = std::string("struct G { float4 p : SV_Position; nointerpolation float3 c : C; uint s : ") + (layers ? "SV_RenderTargetArrayIndex" : "SV_ViewportArrayIndex") +
        "; };\nuint vs(uint id : SV_VertexID) : I { return id; }\n"
        "[maxvertexcount(3)] void gs(triangle uint q[3] : I, uint n : SV_PrimitiveID, inout TriangleStream<G> o) { G v; v.s = n & 1; v.c = float3(n == 0, n == 1, n / 4.0);\n"
        "  for (uint i = 0; i < 3; ++i) { v.p = float4(i == 1 ? 3 : -1, i == 2 ? -3 : 1, n == 0 ? 0.25 : n == 1 ? 0.75 : 0.5, 1); o.Append(v); } }\n" +
        attribute + "float4 ps(G v) : SV_Target { return float4(v.c, 1); }\n";
    Scene s(g, src.c_str());
    const UINT n = layers ? 2 : 1;
    ID3D11Texture2D *t = g.tex(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET, N, N, 1, n), *z = g.tex(DXGI_FORMAT_D32_FLOAT, D3D11_BIND_DEPTH_STENCIL, N, N, 1, n);
    ID3D11RenderTargetView *v = g.rtv(t);
    ID3D11DepthStencilView *d = g.dsv(z);
    if (!v || !d) return Bytes();
    g.ctx->ClearRenderTargetView(v, kGrey);
    g.ctx->ClearDepthStencilView(d, D3D11_CLEAR_DEPTH, 1, 0);
    g.ctx->OMSetRenderTargets(1, &v, d);
    g.depth(TRUE, D3D11_COMPARISON_LESS);
    const D3D11_VIEWPORT p[2] = {{0, 0, 32, N, 0, 1}, {32, 0, 32, N, 0, 1}};
    if (!layers) g.ctx->RSSetViewports(2, p);
    ID3D11Buffer *o = nullptr;
    ID3D11GeometryShader *shader = nullptr;
    if (stream) {
        const D3D11_SO_DECLARATION_ENTRY e[3] = {{0, "SV_Position", 0, 0, 4, 0}, {0, "C", 0, 0, 3, 0}, {0, layers ? "SV_RenderTargetArrayIndex" : "SV_ViewportArrayIndex", 0, 0, 1, 0}};
        const UINT stride = 32, zero = 0;
        ID3DBlob *b = g.compile(src.c_str(), "gs", "gs_5_0");
        if (!b || !g.hr(g.dev->CreateGeometryShaderWithStreamOutput(b->GetBufferPointer(), b->GetBufferSize(), e, 3, &stride, 1, 0, nullptr, &shader), "stream output")) return Bytes();
        o = g.buf(16 * 32, D3D11_BIND_STREAM_OUTPUT | D3D11_BIND_VERTEX_BUFFER, std::vector<char>(16 * 32).data());
        g.ctx->SOSetTargets(1, &o, &zero);
    } else {
        shader = gs(g, src.c_str());
    }
    g.ctx->GSSetShader(shader, nullptr, 0);
    const D3D11_QUERY_DESC qd = {D3D11_QUERY_OCCLUSION, 0};
    ID3D11Query *q = nullptr;
    if (!g.hr(g.dev->CreateQuery(&qd, &q), "query")) return Bytes();
    g.ctx->Begin(q);
    g.ctx->Draw(9, 0);
    g.ctx->End(q);
    UINT64 count = 0;
    HRESULT r;
    while ((r = g.ctx->GetData(q, &count, sizeof count, 0)) == S_FALSE) SwitchToThread();
    g.hr(r, "GetData");
    Bytes out((unsigned char *)&count, (unsigned char *)&count + sizeof count);
    for (UINT i = 0; i < n; ++i) { append(out, g.read(t, 4, i)); append(out, g.read(z, 4, i)); }
    if (stream) append(out, g.read(o));
    return out;
}

// 16 patches of one triangle each, cut into pieces: the primitive number is that of the patch.
// Known difference: WARP gives a geometry shader the patch number plus the number of the triangle
// in the patch, against section 11.7.9.1 of the D3D11.3 specification.
static Bytes tessellated(Gpu &g, bool geometry, bool wire = false)
{
    static const char k[] = CELL NUMBER "struct P { float4 p : P; };\nP vs(uint id : SV_VertexID) { P v; v.p = cell(id / 3, id % 3, 0.5); return v; }\n"
        "struct F { float e[3] : SV_TessFactor; float i : SV_InsideTessFactor; };\nF pc() { F f; f.e[0] = f.e[1] = f.e[2] = f.i = 3; return f; }\n"
        "[domain(\"tri\")] [partitioning(\"integer\")] [outputtopology(\"triangle_cw\")] [outputcontrolpoints(3)] [patchconstantfunc(\"pc\")] P hs(InputPatch<P, 3> q, uint i : SV_OutputControlPointID) { return q[i]; }\n"
        "[domain(\"tri\")] float4 ds(F f, float3 b : SV_DomainLocation, const OutputPatch<P, 3> q) : SV_Position { return q[0].p * b.x + q[1].p * b.y + q[2].p * b.z; }\n"
        "struct G { float4 p : SV_Position; nointerpolation uint n : N; };\n"
        "[maxvertexcount(3)] void gs(triangle float4 q[3] : SV_Position, uint n : SV_PrimitiveID, inout TriangleStream<G> o) { G v; v.n = n; for (uint i = 0; i < 3; ++i) { v.p = q[i]; o.Append(v); } }\n"
        "float4 ps(float4 p : SV_Position, uint i : SV_PrimitiveID) : SV_Target { return color(i); }\nfloat4 pg(G v) : SV_Target { return color(v.n); }\n";
    Scene s(g, k);
    ID3DBlob *h = g.compile(k, "hs", "hs_5_0"), *d = g.compile(k, "ds", "ds_5_0"), *p = g.compile(k, "pg", "ps_5_0");
    ID3D11HullShader *hs = nullptr;
    ID3D11DomainShader *ds = nullptr;
    ID3D11PixelShader *ps = nullptr;
    if (!h || !d || !p || !g.hr(g.dev->CreateHullShader(h->GetBufferPointer(), h->GetBufferSize(), nullptr, &hs), "hs") ||
        !g.hr(g.dev->CreateDomainShader(d->GetBufferPointer(), d->GetBufferSize(), nullptr, &ds), "ds") ||
        !g.hr(g.dev->CreatePixelShader(p->GetBufferPointer(), p->GetBufferSize(), nullptr, &ps), "ps")) return Bytes();
    g.ctx->HSSetShader(hs, nullptr, 0);
    g.ctx->DSSetShader(ds, nullptr, 0);
    if (geometry) { g.ctx->GSSetShader(gs(g, k), nullptr, 0); g.ctx->PSSetShader(ps, nullptr, 0); }
    if (wire) { g.ctx->ClearRenderTargetView(s.v, kBlack); g.raster(D3D11_CULL_NONE, FALSE, TRUE, D3D11_FILL_WIREFRAME); }
    g.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST);
    g.ctx->Draw(48, 0);
    return g.read(s.t, 4);
}

// The brightest value of every cell: lines take different pixels on different rasterizers.
static Bytes brightest(const Bytes &p)
{
    Bytes r(16 * 4);
    for (size_t i = 0; i < p.size() / 4; ++i)
        for (UINT c = 0; c < 4; ++c) { unsigned char &m = r[(i / N / 16 * 4 + i % N / 16) * 4 + c]; m = std::max(m, p[i * 4 + c]); }
    return r;
}

// Edges of triangles that a geometry shader makes: a strip whose triangles change sides, one colour each.
static Bytes wired(Gpu &g, D3D11_CULL_MODE cull, BOOL ccw)
{
    static const char k[] = CELL NUMBER "struct G { float4 p : SV_Position; nointerpolation uint n : N; float2 t : T; };\nuint vs(uint id : SV_VertexID) : I { return id; }\n"
        "[maxvertexcount(5)] void gs(point uint q[1] : I, inout TriangleStream<G> o) { G v; for (uint i = 0; i < 5; ++i) { float2 p = float2(q[0] % 4, q[0] / 4) * 16 + float2(i / 2 * 5 + 1.5, i & 1 ? 13.5 : 1.5);\n"
        "  if (q[0] & 1) p.x = q[0] % 4 * 32 + 14.5 - p.x; v.p = float4(p.x / 32 - 1, 1 - p.y / 32, 0.5, 1); v.n = i; v.t = float2(i, q[0]) / 16; o.Append(v); } }\n"
        "float4 ps(G v) : SV_Target { return float4(color(v.n).rgb, 1); }\n";
    Scene s(g, k);
    g.ctx->ClearRenderTargetView(s.v, kBlack);
    g.ctx->GSSetShader(gs(g, k), nullptr, 0);
    g.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_POINTLIST);
    D3D11_RASTERIZER_DESC d = {};
    d.FillMode = D3D11_FILL_WIREFRAME;
    d.CullMode = cull;
    d.FrontCounterClockwise = ccw;
    d.DepthClipEnable = TRUE;
    ID3D11RasterizerState *r = nullptr;
    if (!g.hr(g.dev->CreateRasterizerState(&d, &r), "raster state")) return Bytes();
    g.ctx->RSSetState(r);
    g.ctx->Draw(16, 0);
    return brightest(g.read(s.t, 4));
}

// A geometry shader that emits a different number of primitives for each input. Every image has other
// positions and colors: what a former draw left in the vertex store does not pass for the right result.
static Bytes emitting(Gpu &g, bool lines, const char *condition, D3D11_CULL_MODE cull = D3D11_CULL_NONE, const char *extra = "", UINT count = 16)
{
    const std::string src = std::string("cbuffer C : register(b0) { uint frame; };\n" CELL NUMBER "struct G { float4 p : SV_Position; nointerpolation uint n : N; };\nuint vs(uint id : SV_VertexID) : I { return id; }\n[maxvertexcount(13)] void gs(point uint q[1] : I, inout ") +
        (lines ? "LineStream" : "TriangleStream") + "<G> o) { G v; uint n = q[0]; for (uint t = 0; t < 3; ++t) { v.n = (n + t + frame * 5) % 31; if (" + condition + ") { for (uint i = 0; i < 4; ++i) { v.p = cell((n * 3 + frame * 7) % 16, i % 3, 0.5); v.p.xy += float2(t, -(float)t) / 64; o.Append(v); } o.RestartStrip(); } }\n" + extra + " }\n"
        "float4 ps(G v) : SV_Target { return float4(color(v.n).rgb, 1); }\n";
    Scene s(g, src.c_str());
    g.ctx->GSSetShader(gs(g, src.c_str()), nullptr, 0);
    g.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_POINTLIST);
    g.raster(cull, FALSE);
    Bytes r;
    for (UINT i = 0; i < 24; ++i) {
        const UINT frame[4] = {i};
        ID3D11Buffer *c = g.buf(16, D3D11_BIND_CONSTANT_BUFFER, frame);
        g.ctx->GSSetConstantBuffers(0, 1, &c);
        g.ctx->ClearRenderTargetView(s.v, kBlack);
        g.ctx->Draw(count, 0);
        append(r, lines ? brightest(g.read(s.t, 4)) : g.read(s.t, 4));
    }
    return r;
}

// A geometry shader with stream output that keeps some of its points or triangles.
static Bytes keeping(Gpu &g, bool points, const char *condition, bool raster)
{
    const std::string src = std::string(CELL NUMBER "struct G { float4 p : SV_Position; nointerpolation uint n : N; };\nuint vs(uint id : SV_VertexID) : I { return id; }\n[maxvertexcount(9)] void gs(point uint q[1] : I, inout ") +
        (points ? "PointStream" : "TriangleStream") + "<G> o) { G v; uint n = q[0]; for (uint t = 0; t < 3; ++t) { v.n = n + t; if (" + condition + ") { for (uint i = 0; i < " + (points ? "1" : "3") + "; ++i) { v.p = cell(n, i, 0.5); v.p.xy += float2(t + 0.5, -(t + 0.5)) / 16; o.Append(v); } o.RestartStrip(); } } }\n"
        "float4 ps(G v) : SV_Target { return float4(color(v.n).rgb, 1); }\n";
    Scene s(g, src.c_str());
    const D3D11_SO_DECLARATION_ENTRY e[2] = {{0, "SV_Position", 0, 0, 4, 0}, {0, "N", 0, 0, 1, 0}};
    const UINT stride = 20, zero = 0;
    ID3D11GeometryShader *shader = nullptr;
    ID3DBlob *b = g.compile(src.c_str(), "gs", "gs_5_0");
    if (!b || !g.hr(g.dev->CreateGeometryShaderWithStreamOutput(b->GetBufferPointer(), b->GetBufferSize(), e, 2, &stride, 1, raster ? 0 : D3D11_SO_NO_RASTERIZED_STREAM, nullptr, &shader), "stream output")) return Bytes();
    ID3D11Buffer *o = g.buf(16 * 9 * 20 * 4, D3D11_BIND_STREAM_OUTPUT | D3D11_BIND_VERTEX_BUFFER, std::vector<char>(16 * 9 * 20 * 4).data());
    g.ctx->GSSetShader(shader, nullptr, 0);
    g.ctx->SOSetTargets(1, &o, &zero);
    g.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_POINTLIST);
    for (UINT i = 0; i < 4; ++i) g.ctx->Draw(16, 0);
    Bytes r = g.read(o);
    append(r, g.read(s.t, 4));
    return r;
}

// A geometry shader that runs several times for each input, or puts out more than the GPU keeps for one run.
static Bytes repeated(Gpu &g, UINT instances, bool large, bool stream, const char *condition = "true", bool raster = true)
{
    char head[256];
    std::snprintf(head, sizeof head, "%s[maxvertexcount(%u)] void gs(point uint q[1] : I, %sinout TriangleStream<G> o) {\n",
                  instances > 1 ? ("[instance(" + std::to_string(instances) + ")] ").c_str() : "", large ? 60u : 8u, instances > 1 ? "uint run : SV_GSInstanceID, " : "");
    const std::string src = std::string(CELL NUMBER "struct G { float4 p : SV_Position; nointerpolation uint n : N; float4 a : A; float4 b : B; float4 c : C; };\nuint vs(uint id : SV_VertexID) : I { return id; }\n") + head +
        (instances > 1 ? "" : "  const uint run = 0;\n") + "  G v; uint n = q[0]; v.a = n; v.b = run; v.c = 1;\n"
        "  for (uint t = 0; t < " + (large ? "15" : "2") + "; ++t) { v.n = (n + t + run * 3) % 31; if (" + condition + ") { for (uint i = 0; i < 4; ++i) { v.a.w = i + t; float2 s = float2(i & 1, i >> 1) * 0.75 + float2(t % 5, t / 5) * 2.5 + float2(run * 2.5, 0) + 0.5;\n"
        "      float2 at = (float2(n % 4, n / 4) * 16 + s) / 32; v.p = float4(at.x - 1, 1 - at.y, 0.5, 1); if (i & 1) v.p.x += 1.0 / 32; if (i > 1) v.p.y -= 1.0 / 32; o.Append(v); } o.RestartStrip(); } } }\n"
        "float4 ps(G v) : SV_Target { return float4(color(v.n).rgb, 1); }\n";
    Scene s(g, src.c_str());
    ID3D11GeometryShader *shader = nullptr;
    ID3D11Buffer *o = nullptr;
    const UINT stride = 24, zero = 0, bytes = 16 * 18 * 4 * 6 * 24;
    if (stream) {
        const D3D11_SO_DECLARATION_ENTRY e[3] = {{0, "SV_Position", 0, 0, 4, 0}, {0, "N", 0, 0, 1, 0}, {0, "A", 0, 3, 1, 0}};
        ID3DBlob *b = g.compile(src.c_str(), "gs", "gs_5_0");
        if (!b || !g.hr(g.dev->CreateGeometryShaderWithStreamOutput(b->GetBufferPointer(), b->GetBufferSize(), e, 3, &stride, 1, raster ? 0 : D3D11_SO_NO_RASTERIZED_STREAM, nullptr, &shader), "stream output")) return Bytes();
        o = g.buf(bytes, D3D11_BIND_STREAM_OUTPUT | D3D11_BIND_VERTEX_BUFFER, std::vector<char>(bytes).data());
        g.ctx->SOSetTargets(1, &o, &zero);
    } else {
        shader = gs(g, src.c_str());
    }
    D3D11_QUERY_DESC q = {D3D11_QUERY_SO_STATISTICS, 0};
    ID3D11Query *count = nullptr;
    if (!g.hr(g.dev->CreateQuery(&q, &count), "query")) return Bytes();
    g.ctx->GSSetShader(shader, nullptr, 0);
    g.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_POINTLIST);
    g.ctx->Begin(count);
    g.ctx->Draw(9, 0);
    g.ctx->Draw(7, 9);
    g.ctx->End(count);
    Bytes r = g.read(s.t, 4);
    if (stream) {
        append(r, g.read(o));
        D3D11_QUERY_DATA_SO_STATISTICS n = {};
        while (g.ctx->GetData(count, &n, sizeof n, 0) == S_FALSE) {}
        append(r, Bytes((unsigned char *)&n, (unsigned char *)&n + sizeof n));
    }
    return r;
}

// Statistics of stream output, and drawing on condition that the buffer was too small.
static Bytes overflow(Gpu &g, UINT room)
{
    static const char k[] = CELL NUMBER "struct G { float4 p : SV_Position; nointerpolation uint n : N; };\nuint vs(uint id : SV_VertexID) : I { return id; }\n"
        "[maxvertexcount(3)] void gs(point uint q[1] : I, inout TriangleStream<G> o) { G v; v.n = q[0]; for (uint i = 0; i < 3; ++i) { v.p = cell(q[0], i, 0.5); o.Append(v); } }\n"
        "float4 ps(G v) : SV_Target { return color(v.n); }\n";
    Scene s(g, k);
    const D3D11_SO_DECLARATION_ENTRY e = {0, "SV_Position", 0, 0, 4, 0};
    const UINT stride = 16, zero = 0, bytes = 16 * 3 * 16;
    ID3D11GeometryShader *shader = nullptr;
    ID3DBlob *b = g.compile(k, "gs", "gs_5_0");
    if (!b || !g.hr(g.dev->CreateGeometryShaderWithStreamOutput(b->GetBufferPointer(), b->GetBufferSize(), &e, 1, &stride, 1, 0, nullptr, &shader), "stream output")) return Bytes();
    ID3D11Buffer *o = g.buf(room * 48, D3D11_BIND_STREAM_OUTPUT | D3D11_BIND_VERTEX_BUFFER, std::vector<char>(bytes).data()), *none = nullptr;
    const D3D11_QUERY_DESC a = {D3D11_QUERY_SO_STATISTICS, 0}, p = {D3D11_QUERY_SO_OVERFLOW_PREDICATE, 0};
    ID3D11Query *count = nullptr;
    ID3D11Predicate *over = nullptr;
    if (!g.hr(g.dev->CreateQuery(&a, &count), "query") || !g.hr(g.dev->CreatePredicate(&p, &over), "predicate")) return Bytes();
    g.ctx->GSSetShader(shader, nullptr, 0);
    g.ctx->SOSetTargets(1, &o, &zero);
    g.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_POINTLIST);
    g.ctx->Begin(over);
    g.ctx->Draw(4, 0);
    g.ctx->Draw(4, 4);
    g.ctx->End(over);
    g.ctx->SOSetTargets(1, &o, &zero);
    g.ctx->Begin(count);
    g.ctx->Draw(8, 0);
    g.ctx->SOSetTargets(1, &none, &zero);
    g.ctx->Draw(10, 0);    // Not streamed, but drawn and counted as needed.
    g.ctx->End(count);
    D3D11_QUERY_DATA_SO_STATISTICS n = {};
    while (g.ctx->GetData(count, &n, sizeof n, 0) == S_FALSE) SwitchToThread();
    BOOL overflowed = FALSE;
    while (g.ctx->GetData(over, &overflowed, sizeof overflowed, 0) == S_FALSE) SwitchToThread();
    g.ctx->GSSetShader(gs(g, k), nullptr, 0);
    g.ctx->SetPredication(over, FALSE);
    g.ctx->Draw(11, 0);
    g.ctx->SetPredication(over, TRUE);
    g.ctx->Draw(12, 0);
    g.ctx->SetPredication(nullptr, FALSE);
    Bytes r = g.read(s.t, 4);
    append(r, g.read(o));
    append(r, Bytes((unsigned char *)&n, (unsigned char *)&n + sizeof n));
    r.push_back(overflowed != FALSE);
    return r;
}

static const Case kCases[] = {
DISTANCES("distances: primitive number", "", false, false, PS_NUMBER),
DISTANCES("distances: clip read", "", false, false, PS_CLIP),
DISTANCES("distances: cull read", "", false, false, PS_CULL),
DISTANCES("distances: both read", "", false, false, PS_BOTH),
DISTANCES("distances: number and clip", "", false, false, PS_NUMBER_CLIP),
DISTANCES("distances: number and cull", "", false, false, PS_NUMBER_CULL),
DISTANCES("distances: geometry shader", DIST_GS, true, false, "float4 ps(V v) : SV_Target { return color(v.n); }\n"),
DISTANCES("distances: geometry shader, clip read", DIST_GS, true, false, PS_CLIP),
DISTANCES("distances: geometry shader, cull read", DIST_GS, true, false, PS_CULL),
DISTANCES("distances: geometry shader, both read", DIST_GS, true, false, PS_BOTH),
DISTANCES("distances: stream output", "", false, true, "float4 ps(V v) : SV_Target { return color(v.n); }\n"),
DISTANCES("distances: stream output, clip read", "", false, true, PS_CLIP),
DISTANCES("distances: stream output, number", "", false, true, PS_NUMBER),

CASE(2, "distances: two in one register") { Scene s(g, CELL NUMBER "struct V { float4 p : SV_Position; float a : SV_ClipDistance0; float b : SV_ClipDistance1; nointerpolation float n : N; };\nV vs(uint id : SV_VertexID) { V v; uint n = id / 3, k = id % 3; v.p = cell(n, k, 0.5); v.n = n; v.a = 20 + k; v.b = n & 1 ? 6.25 - (k == 1) * 14.5 : 30; return v; }\nfloat4 ps(V v) : SV_Target { return float4(v.a / 32, v.b / 32, v.n / 16, 1); }\n");
    g.ctx->Draw(48, 0); return g.read(s.t, 4); }},
CASE(2, "distances: geometry shader reads them") { static const char k[] = DIST_VS "struct G { float4 p : SV_Position; nointerpolation float4 c : C; };\n[maxvertexcount(3)] void gs(triangle V q[3], inout TriangleStream<G> o) { for (uint i = 0; i < 3; ++i) { G v; v.p = q[i].p; v.c = float4(q[1].c / 32 + 0.5, q[2].k / 8 + 0.5); o.Append(v); } }\nfloat4 ps(G v) : SV_Target { return v.c; }\n";
    Scene s(g, k); g.ctx->GSSetShader(gs(g, k), nullptr, 0); g.ctx->Draw(48, 0); return g.read(s.t, 4); }},
CASE(2, "distances: geometry shader reads cull") { static const char k[] = DIST_VS "struct G { float4 p : SV_Position; nointerpolation float4 c : C; };\n[maxvertexcount(3)] void gs(triangle V q[3], inout TriangleStream<G> o) { for (uint i = 0; i < 3; ++i) { G v; v.p = q[i].p; v.c = float4(q[2].k / 8 + 0.5, 0, 1); o.Append(v); } }\nfloat4 ps(G v) : SV_Target { return v.c; }\n";
    Scene s(g, k); g.ctx->GSSetShader(gs(g, k), nullptr, 0); g.ctx->Draw(48, 0); return g.read(s.t, 4); }},
CASE(2, "distances: geometry shader writes them") { static const char k[] = CELL NUMBER DIST_V "float4 vs(uint id : SV_VertexID) : SV_Position { return cell(id / 3, id % 3, 0.5); }\n[maxvertexcount(3)] void gs(triangle float4 q[3] : SV_Position, uint n : SV_PrimitiveID, inout TriangleStream<V> o) { for (uint k = 0; k < 3; ++k) { V v; v.p = q[k]; v.n = n;\n"
    "  v.c = float2(n & 1 ? 6.25 - (k == 1) * 14.5 : 20, 3 + (k == 2) * 5); v.k = float2(1 + k, n % 4 == 2 ? -1 : 2 + k); o.Append(v); } }\nfloat4 ps(V v) : SV_Target { return color(v.n); }\n";
    Scene s(g, k); g.ctx->GSSetShader(gs(g, k), nullptr, 0); g.ctx->Draw(48, 0); return g.read(s.t, 4); }},
CASE(2, "emission: triangles, always") { return emitting(g, false, "n < 99"); }},
CASE(2, "emission: triangles, odd inputs") { return emitting(g, false, "n & 1"); }},
CASE(2, "emission: triangles, even inputs") { return emitting(g, false, "!(n & 1)"); }},
CASE(2, "emission: triangles, as many as the input says") { return emitting(g, false, "t < n % 4"); }},
CASE(2, "emission: lines, odd inputs") { return emitting(g, true, "n & 1"); }},
CASE(2, "emission: lines, even inputs") { return emitting(g, true, "!(n & 1)"); }},
CASE(2, "emission: lines, as many as the input says") { return emitting(g, true, "t < n % 4"); }},
CASE(2, "emission: lines, front culled") { return emitting(g, true, "!(n & 1)", D3D11_CULL_FRONT); }},
CASE(2, "emission: lines, back culled") { return emitting(g, true, "!(n & 1)", D3D11_CULL_BACK); }},
CASE(2, "emission: lines, by a sum") { return emitting(g, true, "cell(n, 1, 0).x * (n & 1 ? -1 : 1) + 2 * (n & 1 ? -1 : 1) > 0"); }},
CASE(2, "stream output of a vertex shader, not drawn") {
    static const char k[] = CELL "float4 vs(uint id : SV_VertexID) : SV_Position { return cell(id / 3, id % 3, 0.5); }\nfloat4 ps() : SV_Target { return 1; }\n";
    Scene s(g, k); ID3D11Buffer *o = streamOut(g, k, false); g.ctx->Draw(24, 0); g.ctx->Draw(24, 24); Bytes r = g.read(o); append(r, g.read(s.t, 4)); return r; }},
CASE(2, "stream output of points: all") { return keeping(g, true, "n < 99", true); }},
CASE(2, "stream output of points: some") { return keeping(g, true, "!(n & 1)", true); }},
CASE(2, "stream output of points: all but one input") { return keeping(g, true, "n != 7", true); }},
CASE(2, "stream output of points: as many as the input says") { return keeping(g, true, "t < n % 4", true); }},
CASE(2, "stream output of triangles: all") { return keeping(g, false, "n < 99", true); }},
CASE(2, "stream output of points: all, not drawn") { return keeping(g, true, "n < 99", false); }},
CASE(2, "stream output of points: some, not drawn") { return keeping(g, true, "!(n & 1)", false); }},
CASE(2, "stream output of triangles: all, not drawn") { return keeping(g, false, "n < 99", false); }},
CASE(2, "stream output of triangles: some, not drawn") { return keeping(g, false, "!(n & 1)", false); }},
CASE(2, "stream output of triangles: some") { return keeping(g, false, "!(n & 1)", true); }},
CASE(2, "stream output of triangles: all but one input") { return keeping(g, false, "n != 7", true); }},
CASE(2, "runs of a geometry shader") { return repeated(g, 4, false, false); }},
CASE(2, "runs of a geometry shader, some primitives") { return repeated(g, 4, false, false, "(n + run + t) % 3"); }},
CASE(2, "runs of a geometry shader: stream output") { return repeated(g, 4, false, true); }},
CASE(2, "runs of a geometry shader: stream output, some primitives") { return repeated(g, 4, false, true, "(n + run + t) % 3"); }},
CASE(2, "runs of a geometry shader: stream output, not drawn") { return repeated(g, 4, false, true, "(n + run + t) % 3", false); }},
CASE(2, "large geometry output") { return repeated(g, 1, true, false); }},
CASE(2, "large geometry output, some primitives") { return repeated(g, 1, true, false, "(n + t) % 3"); }},
CASE(2, "large geometry output: stream output") { return repeated(g, 1, true, true); }},
CASE(2, "large geometry output: stream output, some primitives") { return repeated(g, 1, true, true, "(n + t) % 3"); }},
CASE(2, "large geometry output: stream output, not drawn") { return repeated(g, 1, true, true, "(n + t) % 3", false); }},
CASE(2, "large geometry output, several runs: stream output") { return repeated(g, 2, true, true, "(n + t) % 5"); }},
CASE(2, "small geometry output: stream output and statistics") { return repeated(g, 1, false, true, "(n + t) % 3"); }},
CASE(2, "wireframe with a geometry shader") { static const char k[] = CELL NUMBER "struct G { float4 p : SV_Position; nointerpolation uint n : N; };\nfloat4 vs(uint id : SV_VertexID) : SV_Position { return cell(id / 3, id % 3, 0.5); }\n[maxvertexcount(3)] void gs(triangle float4 q[3] : SV_Position, uint n : SV_PrimitiveID, inout TriangleStream<G> o) { G v; v.n = n; for (uint i = 0; i < 3; ++i) { v.p = q[i]; o.Append(v); } }\nfloat4 ps(G v) : SV_Target { return color(v.n); }\n";
    Scene s(g, k); g.ctx->GSSetShader(gs(g, k), nullptr, 0); g.raster(D3D11_CULL_NONE, FALSE, TRUE, D3D11_FILL_WIREFRAME); g.ctx->Draw(48, 0); return g.read(s.t, 4); }},

CASE(2, "tessellation and geometry shader: primitive number") { return tessellated(g, true); }},
CASE(2, "primitive number: stream output") { static const char k[] = CELL NUMBER "float4 vs(uint id : SV_VertexID) : SV_Position { return cell(id / 3, id % 3, 0.5); }\nfloat4 ps(float4 p : SV_Position, uint i : SV_PrimitiveID) : SV_Target { return color(i); }\n";
    Scene s(g, k); ID3D11Buffer *o = streamOut(g, k); g.ctx->Draw(48, 0); Bytes r = g.read(s.t, 4); append(r, g.read(o)); return r; }},
CASE(2, "primitive number: wireframe") { Scene s(g, CELL NUMBER "float4 vs(uint id : SV_VertexID) : SV_Position { return cell(id / 3, id % 3, 0.5); }\nfloat4 ps(float4 p : SV_Position, uint i : SV_PrimitiveID) : SV_Target { return color(i); }\n");
    g.ctx->ClearRenderTargetView(s.v, kBlack); g.raster(D3D11_CULL_NONE, FALSE, TRUE, D3D11_FILL_WIREFRAME); g.ctx->Draw(48, 0); return brightest(g.read(s.t, 4)); }},
CASE(2, "primitive number: tessellation") { return tessellated(g, false); }},
CASE(2, "primitive number: tessellation, wireframe") { return brightest(tessellated(g, false, true)); }},
CASE(2, "wireframe with a geometry shader, culled") { return wired(g, D3D11_CULL_BACK, FALSE); }},
CASE(2, "wireframe with a geometry shader, front culled") { return wired(g, D3D11_CULL_FRONT, FALSE); }},
CASE(2, "wireframe with a geometry shader, counterclockwise") { return wired(g, D3D11_CULL_BACK, TRUE); }},
CASE(2, "wireframe with a geometry shader, both sides") { return wired(g, D3D11_CULL_NONE, FALSE); }},


CASE(2, "cut strips: triangles") { return cuts(g, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP, "triangle uint q[3] : I"); }},
CASE(2, "cut strips: lines") { return cuts(g, D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP, "line uint q[2] : I"); }},
CASE(2, "cut strips: lines with adjacency") { return cuts(g, D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ, "lineadj uint q[4] : I"); }},
CASE(2, "cut strips: triangles with adjacency") { return cuts(g, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ, "triangleadj uint q[6] : I"); }},

CASE(1, "two viewports, depth") { return early(g, false, ""); }},
CASE(1, "two viewports, early depth") { return early(g, false, "[earlydepthstencil] "); }},
CASE(1, "two layers, depth") { return early(g, true, ""); }},
CASE(1, "two layers, early depth") { return early(g, true, "[earlydepthstencil] "); }},
CASE(1, "two viewports: stream output") { return early(g, false, "", true); }},
CASE(1, "two layers: stream output") { return early(g, true, "", true); }},
CASE(1, "stream output that fits") { return overflow(g, 8); }},
CASE(1, "stream output that does not fit") { return overflow(g, 5); }},

// 20 pairs in both stages, every sampler with a border colour of its own, another one in each stage.
CASE(2, "border colours of 20 pairs in two stages") { std::string k = "SamplerState s[16] : register(s0); Texture2D t[20] : register(t0);\n"; for (int f = 0; f < 2; ++f) { k += f ? "float2 b(uint n) { float2 r = 0;\n" : "float2 a(uint n) { float2 r = 0;\n"; for (int i = 0; i < 20; ++i) k += "if (n == " + std::to_string(i) + ") r = t[" + std::to_string(i) + "].SampleLevel(s[" + std::to_string(i * 7 % 16) + "], float2(3, 3), 0).xy;\n"; k += "return r; }\n"; }
    k += "struct V { float4 p : SV_Position; nointerpolation float2 c : C; nointerpolation uint n : N; };\nV vs(uint id : SV_VertexID, uint n : SV_InstanceID) { V v; float2 q = float2((n % 5 + (id == 1) * 0.9) * 12, (n / 5 + (id == 2) * 0.9) * 16); v.p = float4(q.x / 32 - 1, 1 - q.y / 32, 0.5, 1); v.c = a(n); v.n = n; return v; }\nfloat4 ps(V v) : SV_Target { return float4(v.c, b(v.n)); }\n";
    Scene s(g, k.c_str()); const UINT white = 0xffffffffu; D3D11_SUBRESOURCE_DATA e = {&white, 4, 0}; ID3D11ShaderResourceView *v = g.srv(g.tex(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, 1, 1, 1, 1, 1, 0, &e)), *vs[20]; for (auto &x : vs) x = v;
    for (int f = 0; f < 2; ++f) { ID3D11SamplerState *p[16]; for (int i = 0; i < 16; ++i) { D3D11_SAMPLER_DESC d = {}; d.AddressU = d.AddressV = d.AddressW = D3D11_TEXTURE_ADDRESS_BORDER; d.MaxLOD = 100; d.BorderColor[0] = (i + 1) / 20.0f; d.BorderColor[1] = f ? 0.25f : 0.75f; d.BorderColor[3] = 1; if (!g.hr(g.dev->CreateSamplerState(&d, &p[i]), "sampler")) return Bytes(); }
        if (f) { g.ctx->PSSetSamplers(0, 16, p); g.ctx->PSSetShaderResources(0, 20, vs); } else { g.ctx->VSSetSamplers(0, 16, p); g.ctx->VSSetShaderResources(0, 20, vs); } }
    g.ctx->DrawInstanced(3, 20, 0, 0); return g.read(s.t, 4); }},

CASE(2, "coverage written, smooth lines, no multisampling") { Bytes r; for (int mode = 0; mode < 3; ++mode) { Scene s(g, "float4 vs(uint id : SV_VertexID) : SV_Position { return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0.5, 1); }\nfloat4 ps(float4 p : SV_Position, out uint c : SV_Coverage) : SV_Target { c = p.x < 32 ? 5 : 8; return float4(1, 0.5, 0, 1); }\n");
    ID3D11Texture2D *t = g.tex(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET, N, N, 1, 1, 4); ID3D11RenderTargetView *v = g.rtv(t); if (!v) return Bytes(); g.ctx->ClearRenderTargetView(v, kBlack); g.ctx->OMSetRenderTargets(1, &v, nullptr); D3D11_RASTERIZER_DESC d = {}; d.FillMode = D3D11_FILL_SOLID; d.CullMode = D3D11_CULL_NONE; d.DepthClipEnable = TRUE; d.MultisampleEnable = mode == 1; d.AntialiasedLineEnable = mode == 2;
    ID3D11RasterizerState *q = nullptr; if (!g.hr(g.dev->CreateRasterizerState(&d, &q), "raster state")) return Bytes(); g.ctx->RSSetState(q); g.ctx->Draw(3, 0); g.ctx->ResolveSubresource(s.t, 0, t, 0, DXGI_FORMAT_R8G8B8A8_UNORM); append(r, g.read(s.t, 4)); } return r; }},

CASE(2, "vertex number with a base below the indices") { Scene s(g, CELL NUMBER "struct V { float4 p : SV_Position; nointerpolation float n : N; };\nV vs(uint id : SV_VertexID) { V v; v.p = cell(id / 3, id % 3, 0.5); v.n = id / 3; return v; }\nfloat4 ps(V v) : SV_Target { return color(v.n); }\n");
    uint16_t x[24]; for (int i = 0; i < 24; ++i) x[i] = (uint16_t)i; g.ctx->IASetIndexBuffer(g.buf(sizeof x, D3D11_BIND_INDEX_BUFFER, x), DXGI_FORMAT_R16_UINT, 0); g.ctx->DrawIndexed(24, 0, -5); return g.read(s.t, 4); }},
};

int main(int argc, char **argv) { return edges_main(argc, argv, kCases, ARRAYSIZE(kCases)); }
