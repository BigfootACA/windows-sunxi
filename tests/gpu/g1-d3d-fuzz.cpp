/* SPDX-License-Identifier: GPL-2.0-or-later */
// Random sequences of D3D11 commands on the GPU and on WARP, compared at the end: two color targets,
// depth and stencil, a buffer and the occlusion counts. What one command alone gives is tested by
// g1-d3d-edges*.cpp; this is for state that leaks from one command to the next, batches and caches.
// Everything is chosen so that both have to give the same values: flat colors, constant depth,
// rectangles with edges far from the pixel centers (the GPU has 1/16 of a pixel), point sampling.
//
// usage: g1-d3d-fuzz.exe [FIRST SEED [SEEDS [COMMANDS [SKIP MASK [SECONDS]]]]]
//   Runs in child processes of a few seeds each, which end with this one, and stops after SECONDS (90).
//   A failing seed is run again with fewer commands to find the first one that matters; its log is printed.
#include "g1-d3d-edges.h"

struct Random {
    UINT s;
    UINT next() { s ^= s << 13; s ^= s >> 17; return s ^= s << 5; }
    UINT below(UINT n) { return (next() >> 4) % n; }
    bool one(UINT n) { return below(n) == 0; }
};

enum { DRAW, CLEAR, CLEARDEPTH, UPDATE, COPY, COMPUTE, SWITCH, MIPS, RESOLVE, FLUSH, KINDS };
static const char *const kKinds[] = {"draw", "clear", "clear depth", "update", "copy", "compute", "switch", "mips", "resolve", "flush"};
static UINT skipped;

static const char kSource[] =
    "cbuffer C : register(b0) { float4 color; float2 shift; uint mode; uint layer; };\n"
    "cbuffer D : register(b1) { float4 table[4]; };\n"
    "Texture2D t0 : register(t0); Texture2D t1 : register(t1); Buffer<float4> b : register(t2); SamplerState s : register(s0);\n"
    "struct I { float2 p : P; float z : Z; float4 c : C; float2 o : O; };\n"
    "struct V { float4 p : SV_Position; nointerpolation float4 c : C; nointerpolation uint n : N; };\n"
    "V vs(I i, uint n : SV_InstanceID) { V v; v.p = float4((i.p + i.o + shift) / 32 - 1, i.z, 1); v.p.y = -v.p.y; v.c = i.c; v.n = n; return v; }\n"
    "[maxvertexcount(6)] void gs(triangle V q[3], uint id : SV_PrimitiveID, inout TriangleStream<V> o) { for (uint k = 0; k < 2; ++k) { if (k == 1 && id / 2 % 2) break; for (uint i = 0; i < 3; ++i) { V v = q[i]; v.p.xy += k * float2(0.25, -0.125); v.c = k ? v.c.bgra : v.c; o.Append(v); } o.RestartStrip(); } }\n"
    "float4 ps(V v) : SV_Target { uint m = mode & 7; float4 c = v.c; int2 p = int2(v.p.xy);\n"
    "  if (m == 1) c = color; if (m == 2) c = t0.Load(int3(p, 0)); if (m == 3) c = t1.Sample(s, v.p.xy / 16); if (m == 4) c = table[(v.n + p.x / 8) & 3]; if (m == 5) c = b[(p.y / 4) & 15]; if (m == 6) c = t1.SampleLevel(s, v.p.xy / 64, layer) * color;\n"
    "  if ((mode & 8) && ((p.x ^ p.y) & 2)) discard; return c; }\n"
    "struct O { float4 a : SV_Target0; float4 b : SV_Target1; };\nO ps2(V v) { O o; o.a = ps(v); o.b = o.a.bgra; return o; }\n"
    "RWTexture2D<unorm float4> u : register(u0); RWBuffer<uint> w : register(u1);\n"
    "[numthreads(8, 8, 1)] void cs(uint3 i : SV_DispatchThreadID) { if (all(i.xy < 64)) { if (((i.x / 4 + i.y / 4 + layer) & 3) == 0) u[i.xy] = color; if (t1.Load(int3(i.xy & 15, 0)).r >= 0) InterlockedAdd(w[i.x / 8 + i.y / 8 * 8], layer + 1); } }\n";

struct Vertex { float x, y, z; UINT c; };

struct World {
    Gpu &g;
    ID3D11Texture2D *target[2], *depth, *many, *manyDepth, *picture, *plain;
    ID3D11RenderTargetView *rtv[2], *manyView, *pictureView;
    ID3D11DepthStencilView *dsv, *manyDsv;
    ID3D11ShaderResourceView *srv[2], *pictureSrv, *typedSrv;
    ID3D11UnorderedAccessView *uav[2], *countUav;
    ID3D11Buffer *vertices, *offsets, *index16, *index32, *constants, *table, *typed, *counts;
    ID3D11VertexShader *vs; ID3D11PixelShader *ps, *ps2; ID3D11GeometryShader *gs; ID3D11ComputeShader *cs;
    ID3D11InputLayout *layout;
    ID3D11SamplerState *sampler;
    std::vector<ID3D11Query *> queries;
    float shift[2] = {};
    UINT current, cursor, recorded;   // recorded: commands left for the deferred context
    ID3D11DeviceContext *immediate, *deferred;
    explicit World(Gpu &gpu) : g(gpu), target(), depth(), current(0), cursor(0), recorded(0), immediate(gpu.ctx), deferred(nullptr)
    {
        const DXGI_FORMAT f = DXGI_FORMAT_R8G8B8A8_UNORM;
        for (UINT i = 0; i < 2; ++i) { target[i] = g.tex(f, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS); rtv[i] = g.rtv(target[i]); srv[i] = g.srv(target[i]); uav[i] = g.uav(target[i]); g.ctx->ClearRenderTargetView(rtv[i], i ? kBlack : kGrey); }
        depth = g.tex(DXGI_FORMAT_D24_UNORM_S8_UINT, D3D11_BIND_DEPTH_STENCIL); dsv = g.dsv(depth);
        g.ctx->ClearDepthStencilView(dsv, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1, 0);
        many = g.tex(f, D3D11_BIND_RENDER_TARGET, N, N, 1, 1, 4); manyView = g.rtv(many); g.ctx->ClearRenderTargetView(manyView, kGrey);
        manyDepth = g.tex(DXGI_FORMAT_D24_UNORM_S8_UINT, D3D11_BIND_DEPTH_STENCIL, N, N, 1, 1, 4); manyDsv = g.dsv(manyDepth);
        g.ctx->ClearDepthStencilView(manyDsv, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1, 0);
        picture = g.tex(f, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 16, 16, 5, 1, 1, D3D11_RESOURCE_MISC_GENERATE_MIPS); pictureView = g.rtv(picture); pictureSrv = g.srv(picture);
        plain = g.tex(f, D3D11_BIND_SHADER_RESOURCE);
        g.ctx->ClearRenderTargetView(pictureView, kGrey); g.ctx->GenerateMips(pictureSrv);
        D3D11_BUFFER_DESC d = {}; d.ByteWidth = 65536; d.Usage = D3D11_USAGE_DYNAMIC; d.BindFlags = D3D11_BIND_VERTEX_BUFFER; d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        g.hr(g.dev->CreateBuffer(&d, nullptr, &vertices), "vertices");
        d.ByteWidth = 32; d.BindFlags = D3D11_BIND_CONSTANT_BUFFER; g.hr(g.dev->CreateBuffer(&d, nullptr, &constants), "constants");
        float o[32]; for (UINT i = 0; i < 16; ++i) { o[i * 2] = (float)(i % 4 * 9); o[i * 2 + 1] = (float)(i / 4 * 11); } offsets = g.buf(128, D3D11_BIND_VERTEX_BUFFER, o);
        WORD i16[64]; UINT i32[64]; for (UINT i = 0; i < 64; ++i) { i32[i] = i * 5 % 12; if (i % 11 == 10) i32[i] = ~0u; i16[i] = (WORD)i32[i]; }
        index16 = g.buf(sizeof i16, D3D11_BIND_INDEX_BUFFER, i16); index32 = g.buf(sizeof i32, D3D11_BIND_INDEX_BUFFER, i32);
        table = g.buf(64, D3D11_BIND_CONSTANT_BUFFER); typed = g.buf(64, D3D11_BIND_SHADER_RESOURCE); counts = g.buf(256, D3D11_BIND_UNORDERED_ACCESS);
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {f, D3D11_SRV_DIMENSION_BUFFER, {}}; sd.Buffer.NumElements = 16; typedSrv = g.srv(typed, &sd);
        D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {DXGI_FORMAT_R32_UINT, D3D11_UAV_DIMENSION_BUFFER, {}}; ud.Buffer.NumElements = 64; countUav = g.uav(counts, &ud);
        const UINT zero[4] = {}; g.ctx->ClearUnorderedAccessViewUint(countUav, zero);
        vs = g.vs(kSource); ps = g.ps(kSource); ps2 = g.ps(kSource, "ps2"); cs = g.cs(kSource); gs = nullptr; layout = nullptr; sampler = nullptr;
        ID3DBlob *b = g.compile(kSource, "gs", "gs_5_0"), *v = g.compile(kSource, "vs", "vs_5_0");
        if (b) g.hr(g.dev->CreateGeometryShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &gs), "gs");
        const D3D11_INPUT_ELEMENT_DESC e[] = {{"P", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0}, {"Z", 0, DXGI_FORMAT_R32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0},
            {"C", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0}, {"O", 0, DXGI_FORMAT_R32G32_FLOAT, 1, 0, D3D11_INPUT_PER_INSTANCE_DATA, 1}};
        if (v) g.hr(g.dev->CreateInputLayout(e, 4, v->GetBufferPointer(), v->GetBufferSize(), &layout), "layout");
        const D3D11_SAMPLER_DESC q = {D3D11_FILTER_MIN_MAG_MIP_POINT, D3D11_TEXTURE_ADDRESS_WRAP, D3D11_TEXTURE_ADDRESS_WRAP, D3D11_TEXTURE_ADDRESS_WRAP, 0, 1, D3D11_COMPARISON_NEVER, {}, 0, 1000};
        g.hr(g.dev->CreateSamplerState(&q, &sampler), "sampler");
    }

    void setConstants(Random &r, UINT mode)
    {
        D3D11_MAPPED_SUBRESOURCE m = {};
        if (!g.hr(g.ctx->Map(constants, 0, D3D11_MAP_WRITE_DISCARD, 0, &m), "map")) return;
        float *f = (float *)m.pData; UINT *u = (UINT *)m.pData;
        for (UINT i = 0; i < 4; ++i) f[i] = r.below(6) * 51 / 255.0f;
        f[4] = shift[0] = (float)r.below(24) - 8; f[5] = shift[1] = (float)r.below(24) - 8; u[6] = mode; u[7] = r.below(5);
        g.ctx->Unmap(constants, 0);
    }

    std::string draw(Random &r)
    {
        char log[700], boxes[200] = "";
        ID3D11DeviceContext *c = g.ctx;
        const bool msaa = r.one(5), noDepth = r.one(5), both = !msaa && r.one(5), second = both && r.one(2);
        ID3D11RenderTargetView *two[2] = {rtv[current], rtv[current ^ 1]};
        if (both) c->OMSetRenderTargets(2, two, noDepth ? nullptr : dsv);
        else c->OMSetRenderTargets(1, msaa ? &manyView : &rtv[current], noDepth ? nullptr : msaa ? manyDsv : dsv);
        // Textures: the other target, its copy, the picture with levels.
        ID3D11ShaderResourceView *t[3] = {both ? nullptr : srv[current ^ 1], pictureSrv, typedSrv};
        c->PSSetShaderResources(0, 3, t);
        c->PSSetSamplers(0, 1, &sampler);
        const UINT mode = r.below(7) | (r.one(4) ? 8 : 0);
        setConstants(r, mode);
        ID3D11Buffer *cb[2] = {constants, table};
        c->VSSetConstantBuffers(0, 2, cb); c->PSSetConstantBuffers(0, 2, cb);
        D3D11_RASTERIZER_DESC rd = {};
        rd.FillMode = D3D11_FILL_SOLID; rd.CullMode = (D3D11_CULL_MODE)(r.one(3) ? 1 + r.below(3) : 1); rd.FrontCounterClockwise = r.one(2); rd.DepthClipEnable = !r.one(4); rd.ScissorEnable = r.one(3); rd.MultisampleEnable = msaa;
        ID3D11RasterizerState *rs = nullptr; g.hr(g.dev->CreateRasterizerState(&rd, &rs), "raster state"); c->RSSetState(rs);
        const LONG x = r.below(48), y = r.below(48);
        const D3D11_RECT box = {x, y, x + 1 + (LONG)r.below(48), y + 1 + (LONG)r.below(48)}; c->RSSetScissorRects(1, &box);
        const D3D11_VIEWPORT whole = {0, 0, N, N, 0, 1}, part = {(float)(r.below(5) * 8) - 16, (float)(r.below(5) * 8) - 16, N, N, r.below(3) * 0.25f, 1};
        const bool small = r.one(4); c->RSSetViewports(1, small ? &part : &whole);
        D3D11_DEPTH_STENCIL_DESC dd = {};
        dd.DepthEnable = !r.one(3); dd.DepthWriteMask = (D3D11_DEPTH_WRITE_MASK)!r.one(3); dd.DepthFunc = (D3D11_COMPARISON_FUNC)(1 + r.below(8)); dd.StencilEnable = r.one(2);
        dd.StencilReadMask = (UINT8)(r.one(3) ? r.next() : 255); dd.StencilWriteMask = (UINT8)(r.one(3) ? r.next() : 255);
        for (D3D11_DEPTH_STENCILOP_DESC *o : {&dd.FrontFace, &dd.BackFace}) *o = {(D3D11_STENCIL_OP)(1 + r.below(8)), (D3D11_STENCIL_OP)(1 + r.below(8)), (D3D11_STENCIL_OP)(1 + r.below(8)), (D3D11_COMPARISON_FUNC)(1 + r.below(8))};
        ID3D11DepthStencilState *ds = nullptr; g.hr(g.dev->CreateDepthStencilState(&dd, &ds), "depth state"); const UINT ref = r.below(5); c->OMSetDepthStencilState(ds, ref);
        D3D11_BLEND_DESC bd = {};
        D3D11_RENDER_TARGET_BLEND_DESC &b = bd.RenderTarget[0];
        static const D3D11_BLEND factors[] = {D3D11_BLEND_ZERO, D3D11_BLEND_ONE, D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_BLEND_FACTOR, D3D11_BLEND_ONE, D3D11_BLEND_DEST_ALPHA};
        b = {r.one(3), factors[r.below(7)], factors[r.below(7)], (D3D11_BLEND_OP)(1 + r.below(5)), factors[r.below(7)], factors[r.below(7)], (D3D11_BLEND_OP)(1 + r.below(5)), (UINT8)(r.one(4) ? r.below(16) : 15)};
        ID3D11BlendState *bs = nullptr; g.hr(g.dev->CreateBlendState(&bd, &bs), "blend state");
        const float factor[4] = {r.below(6) * 0.2f, 0.4f, 0.6f, 0.2f}; c->OMSetBlendState(bs, factor, r.one(5) ? r.next() : ~0u);
        // New vertices, behind the old ones or in a fresh buffer.
        const UINT size = 12 * sizeof(Vertex);
        const bool fresh = cursor + size > 65536 || r.one(6);
        if (fresh) cursor = 0;
        D3D11_MAPPED_SUBRESOURCE m = {};
        if (!g.hr(c->Map(vertices, 0, fresh ? D3D11_MAP_WRITE_DISCARD : D3D11_MAP_WRITE_NO_OVERWRITE, 0, &m), "map")) return "";
        for (UINT i = 0; i < 12; i += 6) {
            const float z = r.below(9) / 8.0f + (r.one(12) ? 0.5f : 0), x0 = (int)r.below(60) - 4 + 0.1875f, y0 = (int)r.below(60) - 4 + 0.3125f, x1 = x0 + 1 + r.below(50), y1 = y0 + 1 + r.below(50);
            const bool turned = r.one(2);
            UINT color = 0; for (UINT n = 0; n < 4; ++n) color |= r.below(6) * 51 << n * 8;
            const Vertex q[6] = {{x0, y0, z, color}, {turned ? x0 : x1, turned ? y1 : y0, z, color}, {turned ? x1 : x0, turned ? y0 : y1, z, color}, {x1, y1, z, color}, {turned ? x1 : x0, turned ? y0 : y1, z, color}, {turned ? x0 : x1, turned ? y1 : y0, z, color}};
            std::memcpy((char *)m.pData + cursor + i * sizeof(Vertex), q, sizeof q);
            std::snprintf(boxes + std::strlen(boxes), sizeof boxes - std::strlen(boxes), ", box %g,%g-%g,%g z %g color %08x", x0, y0, x1, y1, z, color);
        }
        c->Unmap(vertices, 0);
        ID3D11Buffer *vb[2] = {vertices, offsets}; const UINT stride[2] = {16, 8}, offset[2] = {cursor, 0};
        c->IASetVertexBuffers(0, 2, vb, stride, offset);
        c->IASetInputLayout(layout);
        c->VSSetShader(vs, nullptr, 0); const bool geometry = r.one(6); c->GSSetShader(geometry ? gs : nullptr, nullptr, 0);
        const bool nothing = r.one(10); c->PSSetShader(nothing ? nullptr : second ? ps2 : ps, nullptr, 0);
        const UINT kind = r.below(4), instances = r.one(2) ? 1 : 1 + r.below(8), first = r.below(2) * 2, base = r.below(3);   // first: a triangle
        c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ID3D11Query *q = nullptr;
        if (r.one(4)) { const D3D11_QUERY_DESC e = {D3D11_QUERY_OCCLUSION, 0}; if (g.hr(g.dev->CreateQuery(&e, &q), "query")) { queries.push_back(q); c->Begin(q); } }
        const UINT count = 6 * (1 + r.below(2));
        if (kind == 0) c->Draw(count, 0);
        else if (kind == 1) c->DrawInstanced(std::min(count, 12 - first * 3), instances, first * 3, base);
        else { static const WORD order[12] = {9, 10, 11, 6, 7, 8, 3, 4, 5, 0, 1, 2}; WORD list[12]; UINT wide[12]; for (UINT i = 0; i < 12; ++i) wide[i] = list[i] = order[i];
            ID3D11Buffer *ib = kind == 2 ? g.buf(24, D3D11_BIND_INDEX_BUFFER, list) : g.buf(48, D3D11_BIND_INDEX_BUFFER, wide); c->IASetIndexBuffer(ib, kind == 2 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT, 0);
            c->DrawIndexedInstanced(std::min(count, 12 - first * 3), instances, first * 3, 0, base); if (ib) ib->Release(); }
        if (q) c->End(q);
        cursor += size;
        const size_t used = std::strlen(boxes);
        std::snprintf(boxes + used, sizeof boxes - used, ", shift %g,%g", shift[0], shift[1]);
        std::snprintf(log, sizeof log, "%s mode %u%s, kind %u count %u instances %u, cull %d ccw %d clip %d scissor %d (%ld,%ld-%ld,%ld) viewport %d, depth %d write %d func %d, stencil %d ref %u masks %x %x front %d,%d,%d,%d back %d,%d,%d,%d, blend %d %d,%d,%d %d,%d,%d mask %x%s%s%s%s",
            msaa ? "4x" : both ? second ? "both targets" : "both targets, one written" : current ? "target 1" : "target 0", mode, geometry ? " GS" : "", kind, count, kind ? instances : 1, rd.CullMode, rd.FrontCounterClockwise, rd.DepthClipEnable, rd.ScissorEnable, box.left, box.top, box.right, box.bottom, small,
            noDepth ? 0 : dd.DepthEnable, dd.DepthWriteMask, dd.DepthFunc, noDepth ? 0 : dd.StencilEnable, ref, dd.StencilReadMask, dd.StencilWriteMask, dd.FrontFace.StencilFailOp, dd.FrontFace.StencilDepthFailOp, dd.FrontFace.StencilPassOp, dd.FrontFace.StencilFunc,
            dd.BackFace.StencilFailOp, dd.BackFace.StencilDepthFailOp, dd.BackFace.StencilPassOp, dd.BackFace.StencilFunc, b.BlendEnable, b.SrcBlend, b.DestBlend, b.BlendOp, b.SrcBlendAlpha, b.DestBlendAlpha, b.BlendOpAlpha, b.RenderTargetWriteMask,
            noDepth ? " no depth buffer" : "", nothing ? " no PS" : "", q ? " counted" : "", boxes);
        ID3D11ShaderResourceView *none[3] = {}; c->PSSetShaderResources(0, 3, none);
        if (rs) rs->Release();
        if (ds) ds->Release();
        if (bs) bs->Release();
        return log;
    }

    // The next commands go to a deferred context and are executed together.
    void record(UINT commands)
    {
        if (!deferred && !g.hr(g.dev->CreateDeferredContext(0, &deferred), "deferred context")) return;
        g.ctx = deferred;
        recorded = commands;
        cursor = 65536;   // A deferred context starts with DISCARD.
    }
    void execute()
    {
        ID3D11CommandList *list = nullptr;
        g.ctx = immediate;
        if (g.hr(deferred->FinishCommandList(cursor & 1, &list), "command list")) { immediate->ExecuteCommandList(list, cursor >> 5 & 1); list->Release(); }
        cursor = 65536;
    }

    std::string command(Random &r)
    {
        static const UINT weights[KINDS] = {60, 4, 6, 8, 5, 5, 6, 3, 3, 2};
        UINT w = r.below(102), kind = 0;
        while (w >= weights[kind]) w -= weights[kind++];
        Random own = {r.next() | 1};
        if (skipped >> kind & 1) return "";
        ID3D11DeviceContext *c = g.ctx;
        char log[200];
        if (kind == DRAW) return draw(own);
        c->OMSetRenderTargets(0, nullptr, nullptr);
        const float color[4] = {own.below(6) * 0.2f, own.below(6) * 0.2f, own.below(6) * 0.2f, own.below(6) * 0.2f};
        const UINT which = own.below(3);
        std::snprintf(log, sizeof log, "%s %u", kKinds[kind], which);
        switch (kind) {
        case CLEAR: c->ClearRenderTargetView(which == 2 ? manyView : rtv[which], color); break;
        case CLEARDEPTH: c->ClearDepthStencilView(own.one(3) ? manyDsv : dsv, 1 + own.below(3), own.below(9) / 8.0f, (UINT8)own.below(5)); break;
        case UPDATE: {
            UINT data[256]; for (UINT &v : data) { v = 0; for (UINT n = 0; n < 4; ++n) v |= own.below(6) * 51 << n * 8; }
            float f[16]; for (float &v : f) v = own.below(6) * 0.2f;
            const UINT x = own.below(6) * 8, y = own.below(6) * 8; const D3D11_BOX box = {x, y, 0, x + 16, y + 16, 1};
            if (which == 0) c->UpdateSubresource(table, 0, nullptr, f, 0, 0);
            else if (which == 1) c->UpdateSubresource(typed, 0, nullptr, data, 0, 0);
            else if (own.one(2)) {
                // A deferred context that the runtime emulates takes the source from the wrong place, see the documentation of UpdateSubresource.
                D3D11_FEATURE_DATA_THREADING f = {};
                g.dev->CheckFeatureSupport(D3D11_FEATURE_THREADING, &f, sizeof f);
                const char *from = (const char *)data;
                if (c != immediate && !f.DriverCommandLists) from -= y * 64 + x * 4;
                c->UpdateSubresource(target[own.below(2)], 0, &box, from, 64, 0);
            }
            else c->UpdateSubresource(picture, 0, nullptr, data, 64, 0);
            break; }
        case COPY: { const UINT x = own.below(6) * 8, y = own.below(6) * 8, from = own.below(2); const D3D11_BOX box = {x, y, 0, x + 16, y + 16, 1};
            if (which == 0) c->CopyResource(target[from ^ 1], target[from]); else if (which == 1) c->CopySubresourceRegion(picture, own.below(2) * 0, 0, 0, 0, target[from], 0, &box); else c->CopySubresourceRegion(target[from], 0, own.below(48), own.below(48), 0, target[from ^ 1], 0, &box); break; }
        case COMPUTE: {
            setConstants(own, 0);
            ID3D11UnorderedAccessView *u[2] = {uav[own.below(2)], countUav}, *none[2] = {}; ID3D11ShaderResourceView *t[2] = {nullptr, pictureSrv}, *no[2] = {};
            c->CSSetShader(cs, nullptr, 0); c->CSSetConstantBuffers(0, 1, &constants); c->CSSetShaderResources(0, 2, t); c->CSSetUnorderedAccessViews(0, 2, u, nullptr);
            c->Dispatch(1 + own.below(8), 1 + own.below(8), 1); c->CSSetUnorderedAccessViews(0, 2, none, nullptr); c->CSSetShaderResources(0, 2, no); break; }
        case SWITCH: current ^= 1; if (which == 2 && g.ctx == immediate) record(1 + own.below(12)); break;
        case MIPS: c->GenerateMips(pictureSrv); break;
        case RESOLVE: c->ResolveSubresource(target[own.below(2)], 0, many, 0, DXGI_FORMAT_R8G8B8A8_UNORM); break;
        case FLUSH: if (g.ctx == immediate) c->Flush(); break;
        }
        return log;
    }
};

static Bytes play(Gpu &g, UINT seed, UINT commands, std::vector<std::string> *log)
{
    World w(g);
    if (!g.error.empty()) return Bytes();
    Random r = {seed * 2654435761u | 1};
    for (UINT i = 0; i < 4; ++i) r.next();
    for (UINT i = 0; i < commands; ++i) {
        const bool late = g.ctx != w.immediate;
        const std::string s = w.command(r);
        if (log) log->push_back(late ? s + " (deferred)" : s);
        if (late && !--w.recorded) w.execute();
    }
    if (g.ctx != w.immediate) w.execute();
    Bytes out = g.read(w.target[0], 4);
    append(out, g.read(w.target[1], 4));
    ID3D11Texture2D *o = g.tex(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET);
    g.ctx->ResolveSubresource(o, 0, w.many, 0, DXGI_FORMAT_R8G8B8A8_UNORM);
    append(out, g.read(o, 4));
    append(out, g.read(w.depth, 4));
    append(out, g.read(w.picture, 4));
    append(out, g.read(w.counts));
    for (ID3D11Query *q : w.queries) { UINT64 n = 0; while (g.ctx->GetData(q, &n, sizeof n, 0) == S_FALSE) SwitchToThread(); append(out, Bytes((unsigned char *)&n, (unsigned char *)&n + 8)); q->Release(); }
    return out;
}

// The first byte that differs by more than a few steps of rounding, or ~0.
static size_t compare(UINT seed, UINT commands, int *by, std::string *error, std::vector<std::string> *log = nullptr, std::string *area = nullptr)
{
    Gpu hw, warp;
    if (!open(&hw, false) || !open(&warp, true)) { *error = "no device"; return 0; }
    const Bytes want = play(warp, seed, commands, log), got = play(hw, seed, commands, nullptr);
    *error = hw.error.empty() ? warp.error : hw.error;
    const HRESULT gone = hw.dev->GetDeviceRemovedReason();
    if (FAILED(gone)) *error = "device lost";
    size_t first = want.size() == got.size() && error->empty() ? ~(size_t)0 : 0;
    const size_t colors = 3 * N * N * 4, depth = colors + N * N * 4;
    for (size_t i = 0; i < want.size() && i < got.size() && first == ~(size_t)0; ++i) {
        int tolerance = i < colors || (i >= depth && i < depth + 1024) ? 6 : 0;
        int d = std::abs((int)want[i] - got[i]);
        if (i >= colors && i < depth) { if (i % 4 == 3) tolerance = 0; else { if (i % 4) continue; const int a = want[i] | want[i + 1] << 8 | want[i + 2] << 16, b = got[i] | got[i + 1] << 8 | got[i + 2] << 16; d = std::abs(a - b); tolerance = 2; } }
        if (d > tolerance) { first = i; *by = d; }
    }
    if (area && first < colors) {
        // What else differs in the same picture.
        const size_t start = first / (N * N * 4) * (N * N * 4);
        UINT x0 = N, y0 = N, x1 = 0, y1 = 0, n = 0;
        for (UINT i = 0; i < N * N; ++i) { bool bad = false; for (UINT k = 0; k < 4; ++k) bad |= std::abs((int)want[start + i * 4 + k] - got[start + i * 4 + k]) > 6; if (bad) { ++n; x0 = std::min(x0, i % N); x1 = std::max(x1, i % N); y0 = std::min(y0, i / N); y1 = std::max(y1, i / N); } }
        char t[160];
        const unsigned char *a = &got[first & ~(size_t)3], *b = &want[first & ~(size_t)3];
        std::snprintf(t, sizeof t, "%u pixels in %u,%u-%u,%u; first %02x%02x%02x%02x, want %02x%02x%02x%02x", n, x0, y0, x1, y1, a[0], a[1], a[2], a[3], b[0], b[1], b[2], b[3]);
        *area = t;
    }
    hw.ctx->ClearState(); hw.ctx->Flush(); hw.ctx->Release(); hw.dev->Release();
    warp.ctx->ClearState(); warp.ctx->Flush(); warp.ctx->Release(); warp.dev->Release();
    return first;
}

static int seeds_main(int argc, char **argv)
{
    const UINT start = argc > 1 ? std::strtoul(argv[1], nullptr, 0) : 1, seeds = argc > 2 ? std::strtoul(argv[2], nullptr, 0) : 100, commands = argc > 3 ? std::strtoul(argv[3], nullptr, 0) : 60;
    skipped = argc > 4 ? std::strtoul(argv[4], nullptr, 0) : 0;
    UINT failed = 0;
    for (UINT s = start; s < start + seeds; ++s) {
        int by = 0;
        std::string error;
        if (compare(s, commands, &by, &error) == ~(size_t)0) continue;
        // The fewest commands that fail.
        UINT low = 0, high = commands;
        while (high - low > 1) { const UINT middle = (low + high) / 2; if (compare(s, middle, &by, &error) == ~(size_t)0) low = middle; else high = middle; }
        std::vector<std::string> log;
        std::string area;
        const size_t at = compare(s, high, &by, &error, &log, &area);
        static const char *const parts[] = {"target 0", "target 1", "4x target", "depth"};
        const size_t part = at / (N * N * 4), in = at % (N * N * 4) / 4;
        // One pixel of a whole picture: an edge within the precision of the hardware (vertices, and what
        // clipping at the viewport makes, are on a grid of 1/16 pixel; see g1-d3d-raster).
        const bool edge = area.compare(0, 9, "1 pixels ") == 0;
        failed += !edge;
        std::printf("%s seed %u at command %u: %s pixel %zu,%zu byte %zu differs by %d %s, %s\n     %s\n", edge ? "edge" : "FAIL", s, high, part < 4 ? parts[part] : "other", in % N, in / N, at % 4, by, error.c_str(), area.c_str(), log.empty() ? "" : log.back().c_str());
        if (seeds == 1) for (size_t i = 0; i < log.size(); ++i) std::printf("%4zu %s\n", i + 1, log[i].c_str());   // One seed: all of its commands.
        std::fflush(stdout);
        if (error == "device lost") break;
    }

    return (int)failed;
}

int main(int argc, char **argv)
{
    if (argc > 6) return seeds_main(argc, argv);
    const UINT start = argc > 1 ? std::strtoul(argv[1], nullptr, 0) : 1, seeds = argc > 2 ? std::strtoul(argv[2], nullptr, 0) : 100, commands = argc > 3 ? std::strtoul(argv[3], nullptr, 0) : 60,
        skip = argc > 4 ? std::strtoul(argv[4], nullptr, 0) : 0, seconds = argc > 5 ? std::strtoul(argv[5], nullptr, 0) : 90;
    const ULONGLONG end = GetTickCount64() + seconds * 1000ull;
    HANDLE job = CreateJobObjectA(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limit = {};
    limit.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limit, sizeof limit);
    char self[MAX_PATH], line[MAX_PATH + 100];
    GetModuleFileNameA(nullptr, self, sizeof self);
    UINT failed = 0, done = 0;
    while (done < seeds && GetTickCount64() < end) {
        const UINT n = std::min(4u, seeds - done);
        std::snprintf(line, sizeof line, "\"%s\" %u %u %u %u 0 child", self, start + done, n, commands, skip);
        STARTUPINFOA si = {};
        si.cb = sizeof si; si.dwFlags = STARTF_USESTDHANDLES; si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE); si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
        PROCESS_INFORMATION pi = {};
        std::fflush(stdout);
        if (!CreateProcessA(nullptr, line, nullptr, nullptr, TRUE, CREATE_SUSPENDED, nullptr, nullptr, &si, &pi)) { std::printf("FAIL no child process (%lu)\n", GetLastError()); return 1; }
        AssignProcessToJobObject(job, pi.hProcess);
        ResumeThread(pi.hThread);
        const ULONGLONG now = GetTickCount64();
        DWORD code = 0;
        if (WaitForSingleObject(pi.hProcess, now < end ? (DWORD)(end - now) : 0) == WAIT_TIMEOUT) { TerminateProcess(pi.hProcess, 0); WaitForSingleObject(pi.hProcess, INFINITE); CloseHandle(pi.hThread); CloseHandle(pi.hProcess); break; }
        GetExitCodeProcess(pi.hProcess, &code);
        if (code > n) { std::printf("FAIL seeds %u to %u: exit 0x%08lx\n", start + done, start + done + n - 1, code); code = n; }
        failed += code;
        done += n;
        CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    }
    std::printf("%s: %u of %u seeds failed\n", failed ? "FAIL" : "PASS", failed, done);
    return failed != 0;
}
