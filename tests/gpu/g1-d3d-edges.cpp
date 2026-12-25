/* SPDX-License-Identifier: GPL-2.0-or-later */
// Headless D3D11 check of uses that the API allows and that programs make
// without noticing: nothing bound, empty or oversized rectangles, clears of
// aspects that a format does not have, copies of multisampled images, typed
// clears, indirect draws and so on. Every case runs on the GPU and on WARP in
// a process of its own, and gives the same bytes on both, within a tolerance.
//
// usage: g1-d3d-edges.exe            all cases, a line for each that differs
//        g1-d3d-edges.exe NAME       the case of this name, in this process; with
//                                    another argument the words that differ
#include "g1-d3d-edges.h"

static const Case kCases[] = {
CASE(2, "plain draw") { Scene s(g); g.ctx->Draw(3, 0); return g.read(s.t, 4); }},
CASE(2, "no pixel shader") { Scene s(g); g.ctx->PSSetShader(nullptr, nullptr, 0); g.ctx->Draw(3, 0); return g.read(s.t, 4); }},
CASE(2, "no target, then a target") { Scene s(g); g.ctx->OMSetRenderTargets(0, nullptr, nullptr); g.ctx->Draw(3, 0);
    g.ctx->OMSetRenderTargets(1, &s.v, nullptr); g.viewport(0, 0, N / 2, N); g.ctx->Draw(3, 0); return g.read(s.t, 4); }},
CASE(2, "no vertices, no instances") { Scene s(g); g.ctx->Draw(0, 0); g.ctx->Draw(2, 0); g.ctx->DrawInstanced(3, 0, 0, 0); g.ctx->DrawInstanced(0, 5, 0, 0);
    return g.read(s.t, 4); }},
CASE(2, "no viewport") { Scene s(g); g.ctx->RSSetViewports(0, nullptr); g.ctx->Draw(3, 0); return g.read(s.t, 4); }},
CASE(2, "empty viewport") { Scene s(g); g.viewport(10, 10, 0, 0); g.ctx->Draw(3, 0); g.viewport(10, 10, 20, 0); g.ctx->Draw(3, 0); return g.read(s.t, 4); }},
CASE(2, "viewport past the target") { Scene s(g); g.viewport(-20, -30, 200, 150); g.ctx->Draw(3, 0); return g.read(s.t, 4); }},
CASE(2, "viewport outside the target") { Scene s(g); g.viewport(500, 500, 100, 100); g.ctx->Draw(3, 0); return g.read(s.t, 4); }},
CASE(2, "fractional viewport") { Scene s(g); g.viewport(3.25f, 5.5f, 40.5f, 33.75f); g.ctx->Draw(3, 0); return g.read(s.t, 4); }},
CASE(2, "scissor on, none set") { Scene s(g); g.raster(D3D11_CULL_NONE, TRUE); g.ctx->Draw(3, 0); return g.read(s.t, 4); }},
CASE(2, "empty and reversed scissor") { Scene s(g); g.raster(D3D11_CULL_NONE, TRUE); D3D11_RECT r = {20, 20, 20, 40}; g.ctx->RSSetScissorRects(1, &r);
    g.ctx->Draw(3, 0); r = {40, 40, 20, 20}; g.ctx->RSSetScissorRects(1, &r); g.ctx->Draw(3, 0); return g.read(s.t, 4); }},
CASE(2, "scissor past the target") { Scene s(g); g.raster(D3D11_CULL_NONE, TRUE); const D3D11_RECT r = {-50, 13, 5000, 41}; g.ctx->RSSetScissorRects(1, &r);
    g.ctx->Draw(3, 0); return g.read(s.t, 4); }},
CASE(2, "nothing bound to the shader") { static const char k[] =
    "Texture2D<float4> a : register(t0); Texture2DArray<float4> b : register(t5); SamplerState q : register(s0); StructuredBuffer<float4> u : register(t2); Buffer<float4> w : register(t3);\n"
    "cbuffer C : register(b0) { float4 c; };\n"
    "float4 vs(uint id : SV_VertexID) : SV_Position { return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0, 1); }\n"
    "float4 ps(float4 p : SV_Position) : SV_Target { return float4(a.Sample(q, p.xy / 64).xy + c.xy + u[1].xy + w[2].xy, b.Load(int4(1, 2, 0, 0)).x + 0.5, 1); }\n";
    Scene s(g, k); g.ctx->Draw(3, 0); return g.read(s.t, 4); }},
CASE(2, "constant buffer too small") { static const char k[] = "cbuffer C : register(b0) { float4 c[64]; };\n"
    "float4 vs(uint id : SV_VertexID) : SV_Position { return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0, 1); }\n"
    "float4 ps(float4 p : SV_Position) : SV_Target { return c[(uint)p.x % 4] + float4(0, 0, 0.3, 0); }\n";
    Scene s(g, k); const float v[8] = {1, 0, 0, 1, 0, 1, 0, 1}; ID3D11Buffer *b = g.buf(32, D3D11_BIND_CONSTANT_BUFFER, v); g.ctx->PSSetConstantBuffers(0, 1, &b);
    g.ctx->Draw(3, 0); return g.read(s.t, 4); }},
CASE(2, "vertex buffer unbound") { static const char k[] = "struct V { float4 p : SV_Position; float4 c : C; };\n"
    "V vs(uint id : SV_VertexID, float4 a : A) { V v; v.p = float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0, 1); v.c = float4(a.xyz + 0.5, 1); return v; }\n"
    "float4 ps(V v) : SV_Target { return v.c; }\n";
    Scene s(g, k); const D3D11_INPUT_ELEMENT_DESC e = {"A", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0};
    ID3DBlob *b = g.compile(k, "vs", "vs_5_0"); ID3D11InputLayout *l = nullptr;
    if (b) g.hr(g.dev->CreateInputLayout(&e, 1, b->GetBufferPointer(), b->GetBufferSize(), &l), "layout");
    g.ctx->IASetInputLayout(l); g.ctx->Draw(3, 0); return g.read(s.t, 4); }},
CASE(2, "vertices past the buffer") { static const char k[] = "struct V { float4 p : SV_Position; float4 c : C; };\n"
    "V vs(uint id : SV_VertexID, float4 a : A) { V v; v.p = float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0, 1); v.c = float4(a.xyz * 0.5 + 0.25, 1); return v; }\n"
    "float4 ps(V v) : SV_Target { return v.c; }\n";
    Scene s(g, k); const D3D11_INPUT_ELEMENT_DESC e = {"A", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0};
    ID3DBlob *b = g.compile(k, "vs", "vs_5_0"); ID3D11InputLayout *l = nullptr;
    if (b) g.hr(g.dev->CreateInputLayout(&e, 1, b->GetBufferPointer(), b->GetBufferSize(), &l), "layout");
    const float v[8] = {1, 1, 1, 1, 1, 1, 1, 1}; ID3D11Buffer *vb = g.buf(32, D3D11_BIND_VERTEX_BUFFER, v); const UINT stride = 16, off = 0;
    g.ctx->IASetVertexBuffers(0, 1, &vb, &stride, &off); g.ctx->IASetInputLayout(l); g.ctx->Draw(3, 0); return g.read(s.t, 4); }},
CASE(2, "index buffer unbound") { Scene s(g); g.ctx->DrawIndexed(3, 0, 0); return g.read(s.t, 4); }},
CASE(2, "strip with cut index") { static const char k[] =
    "float4 vs(uint id : SV_VertexID) : SV_Position { return float4((id / 2) * 0.25 - 0.9, (id & 1) ? 0.8 : -0.8, 0, 1); }\nfloat4 ps() : SV_Target { return 1; }\n";
    Scene s(g, k); const unsigned short i[] = {0, 1, 2, 3, 0xffff, 6, 7, 8, 9, 10, 11, 0xffff, 0xffff, 12, 13, 14, 0}; ID3D11Buffer *b = g.buf(34, D3D11_BIND_INDEX_BUFFER, i);
    g.ctx->IASetIndexBuffer(b, DXGI_FORMAT_R16_UINT, 0); g.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP); g.ctx->DrawIndexed(16, 0, 0); return g.read(s.t, 4); }},
CASE(2, "base vertex and first index") { static const char k[] =
    "float4 vs(uint id : SV_VertexID, uint n : SV_InstanceID) : SV_Position { return float4((id % 3 == 1 ? 1 : -1) + n * 0.5, id % 3 == 2 ? -1 : 1, 0, 1); }\nfloat4 ps() : SV_Target { return 1; }\n";
    Scene s(g, k); const unsigned i[] = {9, 9, 9, 0, 1, 2}; ID3D11Buffer *b = g.buf(24, D3D11_BIND_INDEX_BUFFER, i);
    g.ctx->IASetIndexBuffer(b, DXGI_FORMAT_R32_UINT, 0); g.ctx->DrawIndexedInstanced(3, 2, 3, 6, 4); return g.read(s.t, 4); }},
CASE(2, "points") { static const char k[] =
    "float4 vs(uint id : SV_VertexID) : SV_Position { return float4((id % 8) * 0.25 - 0.875 + 0.0156, (id / 8) * 0.25 - 0.875 + 0.0156, 0, 1); }\nfloat4 ps() : SV_Target { return 1; }\n";
    Scene s(g, k); g.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_POINTLIST); g.ctx->Draw(64, 0); return g.read(s.t, 4); }},
CASE(2, "straight lines") { static const char k[] =
    "float4 vs(uint id : SV_VertexID) : SV_Position { return float4((id & 1) ? 0.75 : -0.75, (id / 2) * 0.25 - 0.875 + 0.0156, 0, 1); }\nfloat4 ps() : SV_Target { return 1; }\n";
    Scene s(g, k); g.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_LINELIST); g.ctx->Draw(16, 0); return g.read(s.t, 4); }},
CASE(2, "second target only") { Scene s(g, "struct V { float4 p : SV_Position; float2 t : T; };\nV vs(uint id : SV_VertexID) { V v; v.t = float2(id == 1 ? 2 : 0, id == 2 ? 2 : 0); v.p = float4(v.t.x * 2 - 1, 1 - v.t.y * 2, 0.5, 1); return v; }\n"
    "struct O { float4 a : SV_Target0; float4 b : SV_Target1; };\nO ps(V v) { O o; o.a = 1; o.b = float4(v.t, 0, 1); return o; }\n");
    ID3D11RenderTargetView *v[2] = {nullptr, s.v}; g.ctx->OMSetRenderTargets(2, v, nullptr); g.ctx->Draw(3, 0); return g.read(s.t, 4); }},
CASE(2, "targets of three formats") { Scene s(g, "struct V { float4 p : SV_Position; float2 t : T; };\nV vs(uint id : SV_VertexID) { V v; v.t = float2(id == 1 ? 2 : 0, id == 2 ? 2 : 0); v.p = float4(v.t.x * 2 - 1, 1 - v.t.y * 2, 0.5, 1); return v; }\n"
    "struct O { float4 a : SV_Target0; float b : SV_Target1; uint2 c : SV_Target2; };\nO ps(V v) { O o; o.a = float4(v.t, 0, 1); o.b = floor(v.t.x * 32); o.c = uint2(v.p.xy) * 3; return o; }\n");
    ID3D11Texture2D *b = g.tex(DXGI_FORMAT_R32_FLOAT, D3D11_BIND_RENDER_TARGET), *c = g.tex(DXGI_FORMAT_R16G16_UINT, D3D11_BIND_RENDER_TARGET);
    ID3D11RenderTargetView *v[3] = {s.v, g.rtv(b), g.rtv(c)}; g.ctx->OMSetRenderTargets(3, v, nullptr); g.ctx->Draw(3, 0);
    Bytes r = g.read(s.t, 4); append(r, g.read(b, 4)); append(r, g.read(c, 4)); return r; }},
CASE(1, "clear of integer and signed formats") { static const struct { DXGI_FORMAT f; UINT n; } k[] = {{DXGI_FORMAT_R32_UINT, 4}, {DXGI_FORMAT_R16G16_SINT, 4}, {DXGI_FORMAT_R8G8B8A8_UINT, 4},
    {DXGI_FORMAT_R8G8B8A8_SNORM, 4}, {DXGI_FORMAT_R16_UNORM, 2}, {DXGI_FORMAT_R8_SINT, 1}, {DXGI_FORMAT_R32G32B32A32_UINT, 16}, {DXGI_FORMAT_R10G10B10A2_UINT, 4}};
    Bytes r; for (const auto &f : k) { ID3D11Texture2D *t = g.tex(f.f, D3D11_BIND_RENDER_TARGET); ID3D11RenderTargetView *v = g.rtv(t); const float c[4] = {3, 1, 2, 1};
    if (v) g.ctx->ClearRenderTargetView(v, c); append(r, g.read(t, f.n)); } return r; }},
CASE(1, "clear of one layer and one level") { ID3D11Texture2D *t = g.tex(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, N, N, 3, 4); Bytes r;
    for (UINT l = 0; l < 4; ++l) for (UINT m = 0; m < 3; ++m) { D3D11_RENDER_TARGET_VIEW_DESC d = {}; d.Format = DXGI_FORMAT_R8G8B8A8_UNORM; d.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
        d.Texture2DArray = {m, l, 1}; const float c[4] = {l * 0.2f, m * 0.3f, 0.5f, 1}; ID3D11RenderTargetView *v = g.rtv(t, &d); if (v) g.ctx->ClearRenderTargetView(v, c); }
    for (UINT i = 0; i < 12; ++i) append(r, g.read(t, 4, i)); return r; }},
CASE(2, "depth clear past 0..1, missing stencil") { Scene s(g); ID3D11Texture2D *z = g.tex(DXGI_FORMAT_D32_FLOAT, D3D11_BIND_DEPTH_STENCIL); ID3D11DepthStencilView *d = g.dsv(z);
    g.ctx->OMSetRenderTargets(1, &s.v, d); g.depth(TRUE, D3D11_COMPARISON_LESS); if (d) g.ctx->ClearDepthStencilView(d, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 2.0f, 3);
    g.viewport(0, 0, N / 2, N); g.ctx->Draw(3, 0); if (d) g.ctx->ClearDepthStencilView(d, D3D11_CLEAR_STENCIL, 0, 3); if (d) g.ctx->ClearDepthStencilView(d, D3D11_CLEAR_DEPTH, -1.0f, 0);
    g.viewport(N / 2, 0, N / 2, N); g.ctx->Draw(3, 0); return g.read(s.t, 4); }},
CASE(2, "stencil only") { Scene s(g); ID3D11Texture2D *z = g.tex(DXGI_FORMAT_D24_UNORM_S8_UINT, D3D11_BIND_DEPTH_STENCIL); ID3D11DepthStencilView *d = g.dsv(z);
    g.ctx->OMSetRenderTargets(1, &s.v, d); g.depth(FALSE, D3D11_COMPARISON_ALWAYS, TRUE); if (d) g.ctx->ClearDepthStencilView(d, D3D11_CLEAR_STENCIL, 0, 7);
    g.viewport(0, 0, N / 2, N); g.ctx->Draw(3, 0); if (d) g.ctx->ClearDepthStencilView(d, D3D11_CLEAR_STENCIL, 0, 8); g.viewport(N / 2, 0, N / 2, N); g.ctx->Draw(3, 0); return g.read(s.t, 4); }},
CASE(2, "read-only depth that is sampled too") { static const char k[] = "Texture2D<float> z : register(t0);\n"
    "float4 vs(uint id : SV_VertexID) : SV_Position { return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0.5, 1); }\nfloat4 ps(float4 p : SV_Position) : SV_Target { return float4(z.Load(int3(p.xy, 0)), p.x / 64, 0, 1); }\n";
    Scene s(g, k); ID3D11Texture2D *z = g.tex(DXGI_FORMAT_R32_TYPELESS, D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE); D3D11_DEPTH_STENCIL_VIEW_DESC d = {};
    d.Format = DXGI_FORMAT_D32_FLOAT; d.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D; ID3D11DepthStencilView *w = g.dsv(z, &d); d.Flags = D3D11_DSV_READ_ONLY_DEPTH; ID3D11DepthStencilView *ro = g.dsv(z, &d);
    D3D11_SHADER_RESOURCE_VIEW_DESC v = {}; v.Format = DXGI_FORMAT_R32_FLOAT; v.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; v.Texture2D.MipLevels = 1; ID3D11ShaderResourceView *sv = g.srv(z, &v);
    if (w) g.ctx->ClearDepthStencilView(w, D3D11_CLEAR_DEPTH, 0.75f, 0); g.ctx->OMSetRenderTargets(1, &s.v, ro); g.ctx->PSSetShaderResources(0, 1, &sv); g.depth(TRUE, D3D11_COMPARISON_LESS);
    g.ctx->Draw(3, 0); return g.read(s.t, 4); }},
CASE(2, "depth clip off") { static const char k[] = "float4 vs(uint id : SV_VertexID) : SV_Position { return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, id == 1 ? 3 : -1, 1); }\nfloat4 ps(float4 p : SV_Position) : SV_Target { return float4(p.z, 0, 0, 1); }\n";
    Scene s(g, k); g.raster(D3D11_CULL_NONE, FALSE, FALSE); g.ctx->Draw(3, 0); return g.read(s.t, 4); }},
CASE(3, "copy and resolve of 4x RGBA16F") { Scene s(g); ID3D11Texture2D *a = g.tex(DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_RENDER_TARGET, N, N, 1, 1, 4),
    *b = g.tex(DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, N, N, 1, 1, 4), *r = g.tex(DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
    ID3D11RenderTargetView *v = g.rtv(a); if (!v || !b || !r) return Bytes(); g.ctx->ClearRenderTargetView(v, kGrey); g.ctx->OMSetRenderTargets(1, &v, nullptr); g.viewport(0, 0, 40, 40); g.ctx->Draw(3, 0);
    g.ctx->CopyResource(b, a); g.ctx->ClearRenderTargetView(v, kBlack); g.ctx->ResolveSubresource(r, 0, b, 0, DXGI_FORMAT_R16G16B16A16_FLOAT);
    static const char k[] = "Texture2D t : register(t0);\nfloat4 vs(uint id : SV_VertexID) : SV_Position { return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0, 1); }\nfloat4 ps(float4 p : SV_Position) : SV_Target { return t.Load(int3(p.xy, 0)) * 0.5; }\n";
    Scene q(g, k); ID3D11ShaderResourceView *sv = g.srv(r); g.ctx->PSSetShaderResources(0, 1, &sv); g.ctx->Draw(3, 0); return g.read(q.t, 4); }},
CASE(2, "copy of 4x RGBA8, read by sample") { Scene s(g); ID3D11Texture2D *a = g.tex(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET, N, N, 1, 1, 4), *b = g.tex(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, N, N, 1, 1, 4);
    ID3D11RenderTargetView *v = g.rtv(a); if (!v || !b) return Bytes(); g.ctx->ClearRenderTargetView(v, kGrey); g.ctx->OMSetRenderTargets(1, &v, nullptr); g.viewport(0, 0, 40, 40); g.ctx->Draw(3, 0); g.ctx->CopyResource(b, a);
    g.ctx->ClearRenderTargetView(v, kBlack);
    static const char k[] = "Texture2DMS<float4, 4> t : register(t0);\nfloat4 vs(uint id : SV_VertexID) : SV_Position { return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0, 1); }\nfloat4 ps(float4 p : SV_Position) : SV_Target { return t.Load(int2(p.xy), (uint)p.x & 3); }\n";
    Scene q(g, k); ID3D11ShaderResourceView *sv = g.srv(b); g.ctx->PSSetShaderResources(0, 1, &sv); g.ctx->Draw(3, 0); return g.read(q.t, 4); }},
CASE(2, "copy of 4x depth") { static const char k[] = "Texture2DMS<float, 4> t : register(t0);\nfloat4 vs(uint id : SV_VertexID) : SV_Position { return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0.5, 1); }\nfloat4 ps(float4 p : SV_Position) : SV_Target { return float4(t.Load(int2(p.xy), 2), 0, 0, 1); }\n";
    ID3D11Texture2D *a = g.tex(DXGI_FORMAT_R32_TYPELESS, D3D11_BIND_DEPTH_STENCIL, N, N, 1, 1, 4), *b = g.tex(DXGI_FORMAT_R32_TYPELESS, D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE, N, N, 1, 1, 4);
    D3D11_DEPTH_STENCIL_VIEW_DESC d = {}; d.Format = DXGI_FORMAT_D32_FLOAT; d.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DMS; ID3D11DepthStencilView *z = g.dsv(a, &d); if (!z || !b) return Bytes();
    Scene s(g, k); g.ctx->ClearDepthStencilView(z, D3D11_CLEAR_DEPTH, 0.25f, 0); g.ctx->OMSetRenderTargets(0, nullptr, z); g.depth(TRUE, D3D11_COMPARISON_ALWAYS); g.ctx->PSSetShader(nullptr, nullptr, 0); g.viewport(0, 0, 40, 40);
    g.ctx->Draw(3, 0); g.ctx->OMSetRenderTargets(0, nullptr, nullptr); g.ctx->CopyResource(b, a); Scene q(g, k); g.depth(FALSE, D3D11_COMPARISON_ALWAYS);
    D3D11_SHADER_RESOURCE_VIEW_DESC v = {}; v.Format = DXGI_FORMAT_R32_FLOAT; v.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMS; ID3D11ShaderResourceView *sv = g.srv(b, &v); g.ctx->PSSetShaderResources(0, 1, &sv); g.ctx->Draw(3, 0);
    return g.read(q.t, 4); }},
CASE(3, "mips of RGBA16F and of an array") { Bytes r; static const DXGI_FORMAT f[] = {DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R8G8B8A8_UNORM};
    static const char k[] = "Texture2DArray t : register(t0);\nfloat4 vs(uint id : SV_VertexID) : SV_Position { return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0, 1); }\n"
    "float4 ps(float4 p : SV_Position) : SV_Target { uint m = p.x < 32 ? 1 : p.y < 32 ? 2 : 3; return t.Load(int4((uint2(p.xy) & 31) >> (m - 1), p.y < 32 ? 1 : 0, m)) * 0.5; }\n";
    for (DXGI_FORMAT x : f) { ID3D11Texture2D *t = g.tex(x, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, N, N, 0, 2, 1, D3D11_RESOURCE_MISC_GENERATE_MIPS); ID3D11ShaderResourceView *sv = g.srv(t); if (!sv) return r;
        Scene s(g); for (UINT l = 0; l < 2; ++l) { D3D11_RENDER_TARGET_VIEW_DESC d = {}; d.Format = x; d.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY; d.Texture2DArray = {0, l, 1}; ID3D11RenderTargetView *v = g.rtv(t, &d);
            g.ctx->OMSetRenderTargets(1, &v, nullptr); g.viewport(l * 8.0f, 0, N, N); g.ctx->ClearRenderTargetView(v, kGrey); g.ctx->Draw(3, 0); }
        g.ctx->OMSetRenderTargets(0, nullptr, nullptr); g.ctx->GenerateMips(sv); Scene q(g, k); g.ctx->PSSetShaderResources(0, 1, &sv); g.ctx->Draw(3, 0); append(r, g.read(q.t, 4)); ID3D11ShaderResourceView *none = nullptr; g.ctx->PSSetShaderResources(0, 1, &none); } return r; }},
CASE(1, "partial updates of levels, layers, BC1") { Bytes r; ID3D11Texture2D *t = g.tex(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, N, N, 3, 2); std::vector<unsigned> p(N * N + 8); for (UINT i = 0; i < p.size(); ++i) p[i] = i * 2654435761u;
    for (UINT i = 0; t && i < 6; ++i) { g.ctx->UpdateSubresource(t, i, nullptr, p.data() + i, N * 4, 0); const D3D11_BOX b = {3, 1, 0, 14, 9, 1}; g.ctx->UpdateSubresource(t, i, &b, p.data() + 77 + i, 60, 0); append(r, g.read(t, 4, i)); }
    ID3D11Texture2D *c = g.tex(DXGI_FORMAT_BC1_UNORM, D3D11_BIND_SHADER_RESOURCE); if (!c) return r; g.ctx->UpdateSubresource(c, 0, nullptr, p.data(), N / 4 * 8, 0); const D3D11_BOX b = {4, 8, 0, 20, 24, 1}; g.ctx->UpdateSubresource(c, 0, &b, p.data() + 900, 32, 0);
    static const char k[] = "Texture2D t : register(t0);\nfloat4 vs(uint id : SV_VertexID) : SV_Position { return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0, 1); }\nfloat4 ps(float4 p : SV_Position) : SV_Target { return t.Load(int3(p.xy, 0)) > 0.98; }\n";
    Scene q(g, k); ID3D11ShaderResourceView *sv = g.srv(c); g.ctx->PSSetShaderResources(0, 1, &sv); g.ctx->Draw(3, 0); append(r, g.read(q.t, 4)); return r; }},
CASE(2, "views of other formats") { static const char k[] = "Texture2D<uint> t : register(t0); Texture2D u : register(t1);\nfloat4 vs(uint id : SV_VertexID) : SV_Position { return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0, 1); }\n"
    "float4 ps(float4 p : SV_Position) : SV_Target { uint a = t.Load(int3(p.xy, 0)); return float4((a & 255) / 255.0, (a >> 23 & 255) / 255.0, u.Load(int3(p.xy, 0)).xy); }\n";
    Scene s(g); ID3D11Texture2D *a = g.tex(DXGI_FORMAT_R32_TYPELESS, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE), *b = g.tex(DXGI_FORMAT_R8G8B8A8_TYPELESS, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
    D3D11_RENDER_TARGET_VIEW_DESC d = {}; d.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D; d.Format = DXGI_FORMAT_R32_FLOAT; ID3D11RenderTargetView *v = g.rtv(a, &d); d.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB; ID3D11RenderTargetView *w = g.rtv(b, &d);
    if (!v || !w) return Bytes(); const float c[4] = {1.5f, 0, 0, 0}; g.ctx->ClearRenderTargetView(v, c); g.ctx->ClearRenderTargetView(w, kGrey); g.ctx->OMSetRenderTargets(1, &w, nullptr); g.viewport(0, 0, 30, N); g.ctx->Draw(3, 0);
    D3D11_SHADER_RESOURCE_VIEW_DESC e = {}; e.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; e.Texture2D.MipLevels = 1; e.Format = DXGI_FORMAT_R32_UINT; ID3D11ShaderResourceView *sv[2]; Scene q(g, k); sv[0] = g.srv(a, &e); e.Format = DXGI_FORMAT_R8G8B8A8_UNORM; sv[1] = g.srv(b, &e);
    g.ctx->PSSetShaderResources(0, 2, sv); g.ctx->Draw(3, 0); return g.read(q.t, 4); }},
CASE(0, "clears of unordered access views") { Bytes r; ID3D11Buffer *b = g.buf(1024, D3D11_BIND_UNORDERED_ACCESS, nullptr, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 16); ID3D11UnorderedAccessView *u = g.uav(b); const UINT k[4] = {1, 2, 3, 4};
    if (u) g.ctx->ClearUnorderedAccessViewUint(u, k); append(r, g.read(b)); ID3D11Texture2D *t = g.tex(DXGI_FORMAT_R32_FLOAT, D3D11_BIND_UNORDERED_ACCESS); ID3D11UnorderedAccessView *w = g.uav(t); const float f[4] = {0.5f, 0, 0, 0}; if (w) g.ctx->ClearUnorderedAccessViewFloat(w, f);
    append(r, g.read(t, 4)); ID3D11Texture2D *q = g.tex(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_UNORDERED_ACCESS); ID3D11UnorderedAccessView *x = g.uav(q); const UINT m[4] = {17, 34, 51, 68}; if (x) g.ctx->ClearUnorderedAccessViewUint(x, m); append(r, g.read(q, 4)); return r; }},
CASE(1, "no target, unordered access writes") { static const char k[] = "RWTexture2D<uint> o : register(u0);\nfloat4 vs(uint id : SV_VertexID) : SV_Position { return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0, 1); }\nvoid ps(float4 p : SV_Position) { o[uint2(p.xy)] = 0x01020304 + uint(p.x); }\n";
    Scene s(g, k); ID3D11Texture2D *t = g.tex(DXGI_FORMAT_R32_UINT, D3D11_BIND_UNORDERED_ACCESS); ID3D11UnorderedAccessView *u = g.uav(t), *none = nullptr; if (!u) return Bytes(); const UINT z[4] = {}; g.ctx->ClearUnorderedAccessViewUint(u, z);
    g.ctx->OMSetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, 1, &u, nullptr); g.viewport(0, 0, 40, 30); g.ctx->Draw(3, 0); g.ctx->OMSetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, 1, &none, nullptr); return g.read(t, 4); }},
CASE(0, "unbound unordered access view") { Bytes r; ID3D11Buffer *b = g.buf(256, D3D11_BIND_UNORDERED_ACCESS, nullptr, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 4); ID3D11UnorderedAccessView *u = g.uav(b); if (!u) return r; const UINT z[4] = {}; g.ctx->ClearUnorderedAccessViewUint(u, z);
    g.ctx->CSSetShader(g.cs("RWStructuredBuffer<uint> o : register(u0); RWStructuredBuffer<uint> x : register(u1); RWTexture2D<float4> y : register(u2);\n[numthreads(8, 8, 1)] void cs(uint3 i : SV_DispatchThreadID, uint l : SV_GroupIndex) { x[l] = 5; y[i.xy] = 1; o[l] = l + 1; }\n"), nullptr, 0);
    g.ctx->CSSetUnorderedAccessViews(0, 1, &u, nullptr); g.ctx->Dispatch(1, 1, 1); return g.read(b); }},
CASE(0, "loads and stores past the end") { Bytes r; ID3D11Buffer *b = g.buf(256, D3D11_BIND_UNORDERED_ACCESS, nullptr, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 4), *c = g.buf(64, D3D11_BIND_UNORDERED_ACCESS, nullptr, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 16);
    ID3D11UnorderedAccessView *u[2] = {g.uav(b), g.uav(c)}; if (!u[0] || !u[1]) return r; const UINT z[4] = {3, 3, 3, 3}; g.ctx->ClearUnorderedAccessViewUint(u[0], z); g.ctx->ClearUnorderedAccessViewUint(u[1], z);
    g.ctx->CSSetShader(g.cs("RWStructuredBuffer<uint> o : register(u0); RWStructuredBuffer<uint4> x : register(u1);\n[numthreads(64, 1, 1)] void cs(uint i : SV_GroupIndex) { uint d; x[i * 2 + 1] = i + 9; o[i + 64] = 77; InterlockedAdd(o[i * 1000 + 64], 5, d); DeviceMemoryBarrier();\n if (i >= 8) o[i] = d + o[i * 64 + 64] + x[i].y + i; }\n"), nullptr, 0);
    g.ctx->CSSetUnorderedAccessViews(0, 2, u, nullptr); g.ctx->Dispatch(1, 1, 1); r = g.read(b); append(r, g.read(c)); return r; }},
CASE(2, "A8 target: clear, draw, write mask, sampled") { static const char k[] = "struct V { float4 p : SV_Position; float2 t : T; };\nV vs(uint id : SV_VertexID) { V v; v.t = float2(id == 1 ? 2 : 0, id == 2 ? 2 : 0); v.p = float4(v.t.x * 2 - 1, 1 - v.t.y * 2, 0.5, 1); return v; }\n"
    "float4 ps(V v) : SV_Target { return float4(0.9, 0.1, 0.3, v.t.x * v.t.y); }\n";
    Scene s(g, k, DXGI_FORMAT_A8_UNORM); if (!s.v) return Bytes(); g.viewport(10, 10, 30, 40); g.ctx->Draw(3, 0);
    D3D11_BLEND_DESC e = {}; e.RenderTarget[0] = {FALSE, D3D11_BLEND_ONE, D3D11_BLEND_ZERO, D3D11_BLEND_OP_ADD, D3D11_BLEND_ONE, D3D11_BLEND_ZERO, D3D11_BLEND_OP_ADD, 7}; ID3D11BlendState *b = nullptr; g.hr(g.dev->CreateBlendState(&e, &b), "blend");
    g.ctx->OMSetBlendState(b, nullptr, ~0u); g.viewport(0, 0, N, 30); g.ctx->Draw(3, 0); g.ctx->OMSetBlendState(nullptr, nullptr, ~0u); Bytes r = g.read(s.t, 1);
    ID3D11ShaderResourceView *sv = g.srv(s.t); Scene q(g, "Texture2D<float4> t : register(t0);\nfloat4 vs(uint id : SV_VertexID) : SV_Position { return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0, 1); }\nfloat4 ps(float4 p : SV_Position) : SV_Target { return t.Load(int3(p.xy, 0)).wxyw; }\n");
    g.ctx->PSSetShaderResources(0, 1, &sv); g.ctx->Draw(3, 0); append(r, g.read(q.t, 4)); return r; }},
CASE(3, "A8 target: blend factors") { Bytes r; static const D3D11_BLEND k[][2] = {{D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA}, {D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA}, {D3D11_BLEND_DEST_ALPHA, D3D11_BLEND_ZERO}, {D3D11_BLEND_INV_DEST_ALPHA, D3D11_BLEND_ONE},
    {D3D11_BLEND_SRC_ALPHA_SAT, D3D11_BLEND_DEST_ALPHA}, {D3D11_BLEND_BLEND_FACTOR, D3D11_BLEND_INV_BLEND_FACTOR}}; static const D3D11_BLEND_OP o[] = {D3D11_BLEND_OP_ADD, D3D11_BLEND_OP_ADD, D3D11_BLEND_OP_ADD, D3D11_BLEND_OP_ADD, D3D11_BLEND_OP_ADD, D3D11_BLEND_OP_REV_SUBTRACT};
    static const char p[] = "struct V { float4 p : SV_Position; float2 t : T; };\nV vs(uint id : SV_VertexID) { V v; v.t = float2(id == 1 ? 2 : 0, id == 2 ? 2 : 0); v.p = float4(v.t.x * 2 - 1, 1 - v.t.y * 2, 0.5, 1); return v; }\nfloat4 ps(V v) : SV_Target { return float4(1, 0, 1, v.t.x); }\n";
    for (UINT i = 0; i < 6; ++i) { Scene s(g, p, DXGI_FORMAT_A8_UNORM); D3D11_BLEND_DESC e = {}; e.RenderTarget[0] = {TRUE, D3D11_BLEND_ZERO, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, k[i][0], k[i][1], o[i], 0xf}; ID3D11BlendState *b = nullptr; g.hr(g.dev->CreateBlendState(&e, &b), "blend");
        const float f[4] = {0, 0, 0, 0.25f}; g.ctx->OMSetBlendState(b, f, ~0u); g.ctx->Draw(3, 0); append(r, g.read(s.t, 1)); } return r; }},
CASE(2, "A8 among other targets, then alone") { Scene s(g, "struct V { float4 p : SV_Position; float2 t : T; };\nV vs(uint id : SV_VertexID) { V v; v.t = float2(id == 1 ? 2 : 0, id == 2 ? 2 : 0); v.p = float4(v.t.x * 2 - 1, 1 - v.t.y * 2, 0.5, 1); return v; }\n"
    "struct O { float4 a : SV_Target0; float4 b : SV_Target1; };\nO ps(V v) { O o; o.a = float4(v.t, 0.5, 0.25); o.b = float4(1, 0, 0, v.t.y); return o; }\n"); ID3D11Texture2D *a = g.tex(DXGI_FORMAT_A8_UNORM, D3D11_BIND_RENDER_TARGET), *c = g.tex(DXGI_FORMAT_A8_UNORM, D3D11_BIND_RENDER_TARGET);
    ID3D11RenderTargetView *v[2] = {s.v, g.rtv(a)}, *w = g.rtv(c); if (!v[1] || !w) return Bytes(); g.ctx->ClearRenderTargetView(v[1], kGrey); g.ctx->ClearRenderTargetView(w, kGrey); D3D11_BLEND_DESC e = {}; e.RenderTarget[0] = {TRUE, D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_DEST_ALPHA, D3D11_BLEND_OP_ADD, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, 0xf};
    ID3D11BlendState *b = nullptr; g.hr(g.dev->CreateBlendState(&e, &b), "blend"); g.ctx->OMSetBlendState(b, nullptr, ~0u); g.ctx->OMSetRenderTargets(2, v, nullptr); g.viewport(0, 0, 40, N); g.ctx->Draw(3, 0); g.ctx->OMSetRenderTargets(1, &w, nullptr); g.ctx->Draw(3, 0);
    g.ctx->OMSetRenderTargets(1, &s.v, nullptr); g.viewport(30, 0, 34, N); g.ctx->Draw(3, 0); Bytes r = g.read(s.t, 4); append(r, g.read(a, 1)); append(r, g.read(c, 1)); return r; }},
CASE(3, "A8 target, 4x, resolved") { Scene s(g, "struct V { float4 p : SV_Position; float2 t : T; };\nV vs(uint id : SV_VertexID) { V v; v.t = float2(id == 1 ? 2 : 0, id == 2 ? 2 : 0); v.p = float4(v.t.x * 2 - 1, 1 - v.t.y * 2, 0.5, 1); return v; }\nfloat4 ps(V v) : SV_Target { return float4(1, 0, 1, v.t.y); }\n");
    ID3D11Texture2D *a = g.tex(DXGI_FORMAT_A8_UNORM, D3D11_BIND_RENDER_TARGET, N, N, 1, 1, 4), *b = g.tex(DXGI_FORMAT_A8_UNORM, D3D11_BIND_RENDER_TARGET); ID3D11RenderTargetView *v = g.rtv(a); if (!v || !b) return Bytes();
    g.ctx->ClearRenderTargetView(v, kGrey); g.ctx->OMSetRenderTargets(1, &v, nullptr); g.viewport(0, 0, 32, N); g.ctx->Draw(3, 0); g.ctx->ResolveSubresource(b, 0, a, 0, DXGI_FORMAT_A8_UNORM); return g.read(b, 1); }},
CASE(3, "blended on an sRGB view of UNORM") { Scene s(g); ID3D11Texture2D *a = g.tex(DXGI_FORMAT_R8G8B8A8_TYPELESS, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE); D3D11_RENDER_TARGET_VIEW_DESC d = {}; d.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D; d.Format = DXGI_FORMAT_R8G8B8A8_UNORM; ID3D11RenderTargetView *v = g.rtv(a, &d);
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB; ID3D11RenderTargetView *w = g.rtv(a, &d); if (!v || !w) return Bytes(); D3D11_BLEND_DESC e = {}; e.RenderTarget[0] = {TRUE, D3D11_BLEND_BLEND_FACTOR, D3D11_BLEND_INV_BLEND_FACTOR, D3D11_BLEND_OP_ADD, D3D11_BLEND_ONE, D3D11_BLEND_ZERO, D3D11_BLEND_OP_ADD, 0xf};
    ID3D11BlendState *b = nullptr; g.hr(g.dev->CreateBlendState(&e, &b), "blend"); const float f[4] = {0.5f, 0.5f, 0.5f, 0.5f}; g.ctx->ClearRenderTargetView(v, kGrey); g.ctx->OMSetRenderTargets(1, &v, nullptr); g.viewport(0, 0, 20, N); g.ctx->Draw(3, 0);
    g.ctx->OMSetRenderTargets(1, &w, nullptr); g.ctx->OMSetBlendState(b, f, ~0u); g.viewport(10, 0, 40, N); g.ctx->Draw(3, 0); g.ctx->OMSetRenderTargets(1, &v, nullptr); g.viewport(30, 10, 10, 40); g.ctx->Draw(3, 0); return g.read(a, 4); }},
CASE(0, "append buffer, counter, indirect dispatch") { Bytes r; ID3D11Buffer *b = g.buf(1024, D3D11_BIND_UNORDERED_ACCESS, nullptr, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 4); D3D11_UNORDERED_ACCESS_VIEW_DESC d = {}; d.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    d.Buffer.NumElements = 256; d.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_APPEND; ID3D11UnorderedAccessView *u = g.uav(b, &d); const UINT args[4] = {3, 1, 1, 0}, zero[4] = {}; ID3D11Buffer *ind = g.buf(16, 0, args, D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS), *n = g.buf(16, 0, zero);
    if (!u || !ind || !n) return r; g.ctx->ClearUnorderedAccessViewUint(u, zero); g.ctx->CSSetShader(g.cs("AppendStructuredBuffer<uint> o : register(u0);\n[numthreads(8, 1, 1)] void cs(uint3 i : SV_DispatchThreadID) { if (i.x & 1) o.Append(7); }\n"), nullptr, 0);
    const UINT start = 5; g.ctx->CSSetUnorderedAccessViews(0, 1, &u, &start); g.ctx->DispatchIndirect(ind, 0); g.ctx->Dispatch(0, 1, 1); g.ctx->CopyStructureCount(n, 4, u); append(r, g.read(b)); append(r, g.read(n)); return r; }},
CASE(0, "groupshared, atomics, typed store") { Bytes r; ID3D11Texture2D *t = g.tex(DXGI_FORMAT_R32_UINT, D3D11_BIND_UNORDERED_ACCESS); ID3D11UnorderedAccessView *u = g.uav(t); if (!u) return r; const UINT z[4] = {}; g.ctx->ClearUnorderedAccessViewUint(u, z);
    g.ctx->CSSetShader(g.cs("RWTexture2D<uint> o : register(u0); groupshared uint s[64];\n[numthreads(8, 8, 1)] void cs(uint3 i : SV_DispatchThreadID, uint l : SV_GroupIndex, uint3 q : SV_GroupID) {\n s[l] = i.x * i.y; GroupMemoryBarrierWithGroupSync();\n"
    " uint m = 0; for (uint k = 0; k < 64; ++k) m = max(m, s[k]); InterlockedAdd(o[i.xy], m + l); InterlockedMax(o[uint2(q.x, 63)], i.x); }\n"), nullptr, 0); g.ctx->CSSetUnorderedAccessViews(0, 1, &u, nullptr); g.ctx->Dispatch(8, 7, 1); return g.read(t, 4); }},
CASE(2, "indirect draws") { static const char k[] = "float4 vs(uint id : SV_VertexID, uint n : SV_InstanceID) : SV_Position { return float4((id % 3 == 1 ? 1 : -1) + n * 0.5, id % 3 == 2 ? -1 : 1, 0, 1); }\nfloat4 ps() : SV_Target { return 1; }\n";
    Scene s(g, k); const UINT a[10] = {0, 3, 2, 0, 0, 3, 0, 0, 0, 0}; ID3D11Buffer *b = g.buf(40, 0, a, D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS); if (b) { g.ctx->DrawInstancedIndirect(b, 20); g.ctx->DrawInstancedIndirect(b, 4); } return g.read(s.t, 4); }},
CASE(0, "volume copies and slices") { Bytes r; D3D11_TEXTURE3D_DESC d = {16, 16, 8, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0}; ID3D11Texture3D *a = nullptr, *b = nullptr, *c = nullptr;
    std::vector<unsigned> p(16 * 16 * 8); for (UINT i = 0; i < p.size(); ++i) p[i] = i * 2654435761u; D3D11_SUBRESOURCE_DATA s = {p.data(), 64, 1024};
    if (!g.hr(g.dev->CreateTexture3D(&d, &s, &a), "volume") || !g.hr(g.dev->CreateTexture3D(&d, &s, &b), "volume")) return r; D3D11_RENDER_TARGET_VIEW_DESC v = {}; v.Format = d.Format; v.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE3D; v.Texture3D = {0, 3, 2};
    ID3D11RenderTargetView *t = g.rtv(b, &v); if (t) g.ctx->ClearRenderTargetView(t, kGrey); const D3D11_BOX x = {2, 3, 1, 11, 9, 4}; g.ctx->CopySubresourceRegion(b, 0, 4, 5, 2, a, 0, &x);
    d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ; if (!g.hr(g.dev->CreateTexture3D(&d, nullptr, &c), "volume staging")) return r; g.ctx->CopyResource(c, b); D3D11_MAPPED_SUBRESOURCE m;
    if (!g.hr(g.ctx->Map(c, 0, D3D11_MAP_READ, 0, &m), "map")) return r; for (UINT z = 0; z < 8; ++z) for (UINT y = 0; y < 16; ++y) { const unsigned char *q = (unsigned char *)m.pData + z * m.DepthPitch + y * m.RowPitch; r.insert(r.end(), q, q + 64); } g.ctx->Unmap(c, 0); return r; }},
CASE(0, "occlusion and statistics queries") { Scene s(g); Bytes r; D3D11_QUERY_DESC d = {D3D11_QUERY_OCCLUSION, 0}; ID3D11Query *q[3] = {}; g.hr(g.dev->CreateQuery(&d, &q[0]), "query"); g.hr(g.dev->CreateQuery(&d, &q[1]), "query"); d.Query = D3D11_QUERY_OCCLUSION_PREDICATE; g.hr(g.dev->CreateQuery(&d, &q[2]), "query");
    if (!q[2]) return r; g.ctx->Begin(q[0]); g.ctx->Draw(3, 0); g.viewport(0, 0, 10, 10); g.ctx->Draw(3, 0); g.ctx->End(q[0]); g.ctx->Begin(q[1]); g.ctx->End(q[1]); g.ctx->Begin(q[2]); g.ctx->Draw(3, 0); g.ctx->End(q[2]);
    for (UINT i = 0; i < 3; ++i) { UINT64 v = 0; HRESULT h; while ((h = g.ctx->GetData(q[i], &v, i < 2 ? 8 : 4, 0)) == S_FALSE) SwitchToThread(); g.hr(h, "GetData"); r.insert(r.end(), (unsigned char *)&v, (unsigned char *)&v + 8); } return r; }},
CASE(0, "stream output") { static const char k[] = "struct O { float4 p : SV_Position; float2 t : T; };\nO vs(uint id : SV_VertexID) { O o; o.p = float4(id, id * 2, 0, 1); o.t = float2(id + 0.5, 9); return o; }\n"; Bytes r; ID3DBlob *b = g.compile(k, "vs", "vs_5_0"); if (!b) return r;
    const D3D11_SO_DECLARATION_ENTRY e[2] = {{0, "SV_Position", 0, 0, 2, 0}, {0, "T", 0, 0, 2, 0}}; const UINT stride = 16, off = 0; ID3D11GeometryShader *gs = nullptr;
    if (!g.hr(g.dev->CreateGeometryShaderWithStreamOutput(b->GetBufferPointer(), b->GetBufferSize(), e, 2, &stride, 1, D3D11_SO_NO_RASTERIZED_STREAM, nullptr, &gs), "stream output")) return r; float init[64] = {}; ID3D11Buffer *o = g.buf(256, D3D11_BIND_STREAM_OUTPUT | D3D11_BIND_VERTEX_BUFFER, init);
    g.ctx->VSSetShader(g.vs(k), nullptr, 0); g.ctx->GSSetShader(gs, nullptr, 0); g.ctx->SOSetTargets(1, &o, &off); g.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_POINTLIST); g.ctx->Draw(9, 0); ID3D11Buffer *none = nullptr; g.ctx->SOSetTargets(1, &none, &off); return g.read(o); }},
CASE(2, "geometry shader") { static const char k[] = "struct O { float4 p : SV_Position; };\nO vs(uint id : SV_VertexID) { O o; o.p = float4((id % 4) * 0.5 - 0.75, (id / 4) * 0.5 - 0.75, 0, 1); return o; }\n"
    "[maxvertexcount(4)] void gs(point O i[1], inout TriangleStream<O> s) { O o; for (uint k = 0; k < 4; ++k) { o.p = i[0].p + float4((k & 1) ? 0.125 : -0.125, (k & 2) ? 0.125 : -0.125, 0, 0); s.Append(o); } }\nfloat4 ps() : SV_Target { return 1; }\n";
    Scene s(g, k); ID3DBlob *b = g.compile(k, "gs", "gs_5_0"); ID3D11GeometryShader *gs = nullptr; if (b) g.hr(g.dev->CreateGeometryShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &gs), "gs"); g.ctx->GSSetShader(gs, nullptr, 0);
    g.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_POINTLIST); g.ctx->Draw(16, 0); return g.read(s.t, 4); }},
CASE(2, "tessellation") { static const char k[] = "struct O { float4 p : SV_Position; };\nO vs(uint id : SV_VertexID) { O o; o.p = float4((id & 1) ? 0.75 : -0.75, (id & 2) ? 0.75 : -0.75, 0, 1); return o; }\nstruct C { float e[4] : SV_TessFactor; float i[2] : SV_InsideTessFactor; };\n"
    "C pc(InputPatch<O, 4> p) { C c; c.e[0] = c.e[1] = c.e[2] = c.e[3] = 4; c.i[0] = c.i[1] = 4; return c; }\n[domain(\"quad\")][partitioning(\"integer\")][outputtopology(\"triangle_cw\")][outputcontrolpoints(4)][patchconstantfunc(\"pc\")]\nO hs(InputPatch<O, 4> p, uint i : SV_OutputControlPointID) { return p[i]; }\n"
    "[domain(\"quad\")] O ds(C c, float2 u : SV_DomainLocation, const OutputPatch<O, 4> p) { O o; o.p = lerp(lerp(p[0].p, p[1].p, u.x), lerp(p[2].p, p[3].p, u.x), u.y); return o; }\nfloat4 ps(float4 p : SV_Position) : SV_Target { return float4(p.xy / 64, 0, 1); }\n";
    Scene s(g, k); ID3DBlob *h = g.compile(k, "hs", "hs_5_0"), *d = g.compile(k, "ds", "ds_5_0"); ID3D11HullShader *hs = nullptr; ID3D11DomainShader *ds = nullptr; if (!h || !d) return Bytes(); g.hr(g.dev->CreateHullShader(h->GetBufferPointer(), h->GetBufferSize(), nullptr, &hs), "hs");
    g.hr(g.dev->CreateDomainShader(d->GetBufferPointer(), d->GetBufferSize(), nullptr, &ds), "ds"); g.ctx->HSSetShader(hs, nullptr, 0); g.ctx->DSSetShader(ds, nullptr, 0); g.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_4_CONTROL_POINT_PATCHLIST); g.ctx->Draw(4, 0); return g.read(s.t, 4); }},
CASE(2, "blend factor, write mask, sample mask 0") { Scene s(g); D3D11_BLEND_DESC d = {}; d.RenderTarget[0] = {TRUE, D3D11_BLEND_BLEND_FACTOR, D3D11_BLEND_INV_BLEND_FACTOR, D3D11_BLEND_OP_ADD, D3D11_BLEND_ONE, D3D11_BLEND_ZERO, D3D11_BLEND_OP_MAX, 0x5};
    ID3D11BlendState *b = nullptr; g.hr(g.dev->CreateBlendState(&d, &b), "blend"); const float f[4] = {0.3f, 0.6f, 0.9f, 0.5f}; g.ctx->OMSetBlendState(b, f, ~0u); g.viewport(0, 0, 40, N); g.ctx->Draw(3, 0); g.ctx->OMSetBlendState(b, f, 0); g.viewport(0, 0, N, N); g.ctx->Draw(3, 0); return g.read(s.t, 4); }},
CASE(3, "sampling with border and mirror") { static const char k[] = "Texture2D t : register(t0); SamplerState a : register(s0);\nstruct V { float4 p : SV_Position; float2 t : T; };\nV vs(uint id : SV_VertexID) { V v; v.t = float2(id == 1 ? 2 : 0, id == 2 ? 2 : 0); v.p = float4(v.t.x * 2 - 1, 1 - v.t.y * 2, 0.5, 1); return v; }\n"
    "float4 ps(V v) : SV_Target { return t.SampleLevel(a, v.t * 3 - 1, 0); }\n"; std::vector<unsigned> p(64); for (UINT i = 0; i < 64; ++i) p[i] = 0xff000000u | (i * 4) << 16 | ((i & 7) * 36) << 8 | (i >> 3) * 36; const D3D11_SUBRESOURCE_DATA in = {p.data(), 32, 0};
    Scene s(g, k); ID3D11ShaderResourceView *sv = g.srv(g.tex(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, 8, 8, 1, 1, 1, 0, &in)); D3D11_SAMPLER_DESC d = {}; d.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT; d.AddressU = D3D11_TEXTURE_ADDRESS_BORDER; d.AddressV = D3D11_TEXTURE_ADDRESS_MIRROR; d.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
    d.BorderColor[0] = 0.7f; d.BorderColor[1] = 0.1f; d.BorderColor[2] = 0.4f; d.BorderColor[3] = 0.6f; d.MaxLOD = D3D11_FLOAT32_MAX; d.ComparisonFunc = D3D11_COMPARISON_NEVER; ID3D11SamplerState *q = nullptr; g.hr(g.dev->CreateSamplerState(&d, &q), "sampler"); g.ctx->PSSetShaderResources(0, 1, &sv); g.ctx->PSSetSamplers(0, 1, &q);
    g.ctx->Draw(3, 0); return g.read(s.t, 4); }},
CASE(0, "RGBA32F bits: NaN, denormals, infinity") { ID3D11Texture2D *a = g.tex(DXGI_FORMAT_R32G32B32A32_FLOAT, D3D11_BIND_SHADER_RESOURCE, 16, 16), *b = g.tex(DXGI_FORMAT_R32G32B32A32_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, 16, 16); std::vector<unsigned> p(1024);
    for (UINT i = 0; i < 1024; ++i) p[i] = i % 5 == 0 ? 0x7fc12345 + i : i % 5 == 1 ? i + 1 : i % 5 == 2 ? 0xff800000 : i % 5 == 3 ? 0x80000000 | i : i * 2654435761u; if (!a || !b) return Bytes(); g.ctx->UpdateSubresource(a, 0, nullptr, p.data(), 256, 0); g.ctx->CopyResource(b, a); return g.read(b, 16); }},
CASE(0, "RGBA32F bits, copied by the GPU") { ID3D11Texture2D *a = g.tex(DXGI_FORMAT_R32G32B32A32_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, 16, 16, 2, 2), *b = g.tex(DXGI_FORMAT_R32G32B32A32_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, 16, 16, 2, 2); std::vector<unsigned> p(1100);
    for (UINT i = 0; i < 1100; ++i) p[i] = i % 5 == 0 ? 0x7fc12345 + i : i % 5 == 1 ? i + 1 : i % 5 == 2 ? 0xff800000 : i % 5 == 3 ? 0x80000000 | i : i * 2654435761u; if (!a || !b) return Bytes(); for (UINT s = 0; s < 4; ++s) g.ctx->UpdateSubresource(a, s, nullptr, p.data() + s, 256, 0);
    g.ctx->CopyResource(b, a); Bytes r; for (UINT s = 0; s < 4; ++s) append(r, g.read(b, 16, s)); return r; }},
#define UNBOUND(name, decl, expr) CASE(2, name) { static const char k[] = decl "float4 vs(uint id : SV_VertexID) : SV_Position { return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0, 1); }\n" \
    "float4 ps(float4 p : SV_Position) : SV_Target { return float4((" expr ").xy, 0.5, 1); }\n"; Scene s(g, k); g.ctx->Draw(3, 0); return g.read(s.t, 4); }}
UNBOUND("unbound texture", "Texture2D<float4> a : register(t0); SamplerState q : register(s0);\n", "a.Sample(q, p.xy / 64)"),
UNBOUND("unbound texture, loaded", "Texture2D<float4> a : register(t3);\n", "a.Load(int3(1, 2, 0))"),
UNBOUND("unbound array", "Texture2DArray<float4> a : register(t5);\n", "a.Load(int4(1, 2, 0, 0))"),
UNBOUND("unbound cube", "TextureCube<float4> a : register(t1); SamplerState q : register(s0);\n", "a.Sample(q, float3(p.xy, 1))"),
UNBOUND("unbound volume", "Texture3D<float4> a : register(t1);\n", "a.Load(int4(1, 2, 0, 0))"),
UNBOUND("unbound integer texture", "Texture2D<uint4> a : register(t0);\n", "a.Load(int3(1, 2, 0))"),
UNBOUND("unbound 4x texture", "Texture2DMS<float4, 4> a : register(t0);\n", "a.Load(int2(1, 2), 0)"),
UNBOUND("unbound structured buffer", "StructuredBuffer<float4> a : register(t2);\n", "a[1]"),
UNBOUND("unbound raw buffer", "ByteAddressBuffer a : register(t2);\n", "asfloat(a.Load2(4))"),
UNBOUND("unbound typed buffer", "Buffer<float4> a : register(t3);\n", "a[2]"),
UNBOUND("unbound constant buffer", "cbuffer C : register(b0) { float4 a; };\n", "a"),
UNBOUND("size of an unbound texture", "Texture2D<float4> a : register(t0);\nfloat2 z() { uint w, h; a.GetDimensions(w, h); return float2(w, h); }\n", "z()"),
CASE(2, "id before the vertex data") { static const char k[] = "struct V { float4 p : SV_Position; float4 c : C; };\n"
    "V vs(uint id : SV_VertexID, float4 a : A, uint n : SV_InstanceID, float2 b : B) { V v; v.p = float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0, 1); v.c = float4(a.x, b.y, a.z * 0.5, 1); return v; }\n"
    "float4 ps(V v) : SV_Target { return v.c; }\n";
    Scene s(g, k); const D3D11_INPUT_ELEMENT_DESC e[2] = {{"A", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0}, {"B", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0}};
    ID3DBlob *b = g.compile(k, "vs", "vs_5_0"); ID3D11InputLayout *l = nullptr;
    if (b) g.hr(g.dev->CreateInputLayout(e, 2, b->GetBufferPointer(), b->GetBufferSize(), &l), "layout");
    const float v[18] = {0, 1, 1, 1, 0, 0.5f, 1, 1, 1, 1, 0, 0.5f, 0, 1, 1, 1, 0, 1}; ID3D11Buffer *vb = g.buf(72, D3D11_BIND_VERTEX_BUFFER, v); const UINT stride = 24, off = 0;
    g.ctx->IASetVertexBuffers(0, 1, &vb, &stride, &off); g.ctx->IASetInputLayout(l); g.ctx->Draw(3, 0); return g.read(s.t, 4); }},
CASE(2, "only part of the vertex buffers bound") { static const char k[] = "struct V { float4 p : SV_Position; float4 c : C; };\n"
    "V vs(float4 a : A, float4 b : B, uint id : SV_VertexID) { V v; v.p = float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0, 1); v.c = float4(a.x, b.y + 0.5, 0.25, 1); return v; }\n"
    "float4 ps(V v) : SV_Target { return v.c; }\n";
    Scene s(g, k); const D3D11_INPUT_ELEMENT_DESC e[2] = {{"A", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0}, {"B", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 0, D3D11_INPUT_PER_VERTEX_DATA, 0}};
    ID3DBlob *b = g.compile(k, "vs", "vs_5_0"); ID3D11InputLayout *l = nullptr;
    if (b) g.hr(g.dev->CreateInputLayout(e, 2, b->GetBufferPointer(), b->GetBufferSize(), &l), "layout");
    const float v[12] = {0, 1, 1, 1, 1, 1, 1, 1, 0.5f, 1, 1, 1}; ID3D11Buffer *vb = g.buf(48, D3D11_BIND_VERTEX_BUFFER, v); const UINT stride = 16, off = 0;
    g.ctx->IASetVertexBuffers(0, 1, &vb, &stride, &off); g.ctx->IASetInputLayout(l); g.ctx->Draw(3, 0); return g.read(s.t, 4); }},
CASE(2, "drawn depth, then sampled read-only") { static const char k[] = "Texture2D<float> z : register(t0);\n"
    "float4 vs(uint id : SV_VertexID) : SV_Position { return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, id == 1 ? 0.9 : 0.1, 1); }\nfloat4 ps(float4 p : SV_Position) : SV_Target { return float4(z.Load(int3(p.xy, 0)), p.z, 0, 1); }\n";
    Scene s(g, k); ID3D11Texture2D *z = g.tex(DXGI_FORMAT_R24G8_TYPELESS, D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE); D3D11_DEPTH_STENCIL_VIEW_DESC d = {};
    d.Format = DXGI_FORMAT_D24_UNORM_S8_UINT; d.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D; ID3D11DepthStencilView *w = g.dsv(z, &d); d.Flags = D3D11_DSV_READ_ONLY_DEPTH | D3D11_DSV_READ_ONLY_STENCIL; ID3D11DepthStencilView *ro = g.dsv(z, &d);
    D3D11_SHADER_RESOURCE_VIEW_DESC v = {}; v.Format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS; v.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; v.Texture2D.MipLevels = 1; ID3D11ShaderResourceView *sv = g.srv(z, &v), *none = nullptr;
    for (UINT i = 0; i < 3; ++i) { g.ctx->PSSetShaderResources(0, 1, &none); if (w) g.ctx->ClearDepthStencilView(w, D3D11_CLEAR_DEPTH, 0.75f, 0); g.ctx->OMSetRenderTargets(1, &s.v, w); g.depth(TRUE, D3D11_COMPARISON_LESS); g.viewport(0, 0, 20 + 10 * i, 50); g.ctx->Draw(3, 0);
        g.ctx->OMSetRenderTargets(1, &s.v, ro); g.ctx->PSSetShaderResources(0, 1, &sv); g.depth(TRUE, D3D11_COMPARISON_LESS_EQUAL); g.viewport(0, 0, N, N); g.ctx->Draw(3, 0); }
    return g.read(s.t, 4); }},
CASE(2, "sampled 4x depth") { static const char k[] = "Texture2DMS<float, 4> t : register(t0);\nfloat4 vs(uint id : SV_VertexID) : SV_Position { return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0.5, 1); }\nfloat4 ps(float4 p : SV_Position) : SV_Target { return float4(t.Load(int2(p.xy), 2), 0, 0, 1); }\n";
    ID3D11Texture2D *a = g.tex(DXGI_FORMAT_R32_TYPELESS, D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE, N, N, 1, 1, 4); D3D11_DEPTH_STENCIL_VIEW_DESC d = {}; d.Format = DXGI_FORMAT_D32_FLOAT; d.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DMS;
    ID3D11DepthStencilView *z = g.dsv(a, &d); if (!z) return Bytes(); Scene s(g, k); g.ctx->ClearDepthStencilView(z, D3D11_CLEAR_DEPTH, 0.25f, 0); g.ctx->OMSetRenderTargets(0, nullptr, z); g.depth(TRUE, D3D11_COMPARISON_ALWAYS); g.ctx->PSSetShader(nullptr, nullptr, 0);
    g.viewport(0, 0, 40, 40); g.ctx->Draw(3, 0); g.ctx->OMSetRenderTargets(0, nullptr, nullptr); Scene q(g, k); g.depth(FALSE, D3D11_COMPARISON_ALWAYS); D3D11_SHADER_RESOURCE_VIEW_DESC v = {}; v.Format = DXGI_FORMAT_R32_FLOAT; v.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMS;
    ID3D11ShaderResourceView *sv = g.srv(a, &v); g.ctx->PSSetShaderResources(0, 1, &sv); g.ctx->Draw(3, 0); return g.read(q.t, 4); }},
#define TYPELESS(name, family, target, view, type, scale) CASE(3, name) { static const char k[] = "Texture2D<" type "> t : register(t0);\nstruct V { float4 p : SV_Position; float2 t : T; };\n" \
    "V vs(uint id : SV_VertexID) { V v; v.t = float2(id == 1 ? 2 : 0, id == 2 ? 2 : 0); v.p = float4(v.t.x * 2 - 1, 1 - v.t.y * 2, 0.5, 1); return v; }\nfloat4 ps(V v) : SV_Target { return float4(v.t, 0.25, 1); }\n" \
    "uint4 four(uint v) { return v; }\nuint4 four(uint2 v) { return v.xyxy; }\nuint4 four(uint4 v) { return v; }\nuint4 four(float4 v) { return uint4(v * 255 + 0.5) << 15; }\n" \
    "float4 pr(V v) : SV_Target { uint4 a = four(t.Load(int3(v.p.xy, 0))); return float4((a >> " scale " & 255) / 255.0); }\n"; \
    ID3D11Texture2D *a = g.tex(family, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE); D3D11_RENDER_TARGET_VIEW_DESC d = {}; d.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D; d.Format = target; ID3D11RenderTargetView *w = g.rtv(a, &d); if (!w) return Bytes(); \
    Scene s(g, k); g.ctx->ClearRenderTargetView(w, kGrey); g.ctx->OMSetRenderTargets(1, &w, nullptr); g.viewport(0, 0, 40, 50); g.ctx->Draw(3, 0); D3D11_SHADER_RESOURCE_VIEW_DESC e = {}; e.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; e.Texture2D.MipLevels = 1; e.Format = view; \
    ID3D11ShaderResourceView *sv = g.srv(a, &e); Scene q(g, k); g.ctx->PSSetShader(g.ps(k, "pr"), nullptr, 0); g.ctx->PSSetShaderResources(0, 1, &sv); g.ctx->Draw(3, 0); return g.read(q.t, 4); }}
TYPELESS("typeless R32: float seen as uint", DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R32_UINT, "uint", "20"),
TYPELESS("typeless RG32: float seen as uint", DXGI_FORMAT_R32G32_TYPELESS, DXGI_FORMAT_R32G32_FLOAT, DXGI_FORMAT_R32G32_UINT, "uint2", "20"),
TYPELESS("typeless RGBA32: float seen as uint", DXGI_FORMAT_R32G32B32A32_TYPELESS, DXGI_FORMAT_R32G32B32A32_FLOAT, DXGI_FORMAT_R32G32B32A32_UINT, "uint4", "20"),
TYPELESS("typeless RGBA16: float seen as uint", DXGI_FORMAT_R16G16B16A16_TYPELESS, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_UINT, "uint4", "6"),
TYPELESS("typeless RG16: float seen as uint", DXGI_FORMAT_R16G16_TYPELESS, DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R16G16_UINT, "uint2", "6"),
TYPELESS("typeless R16: float seen as uint", DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_R16_FLOAT, DXGI_FORMAT_R16_UINT, "uint", "6"),
TYPELESS("typeless RGBA8: unorm seen as uint", DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UINT, "uint4", "0"),
TYPELESS("typeless RGBA8: srgb seen as unorm", DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_R8G8B8A8_UNORM, "float4", "15"),
TYPELESS("typeless BGRA8: srgb seen as unorm", DXGI_FORMAT_B8G8R8A8_TYPELESS, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, DXGI_FORMAT_B8G8R8A8_UNORM, "float4", "15"),
TYPELESS("typeless RGB10A2: unorm seen as uint", DXGI_FORMAT_R10G10B10A2_TYPELESS, DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R10G10B10A2_UINT, "uint4", "2"),
TYPELESS("typeless RG8: unorm seen as uint", DXGI_FORMAT_R8G8_TYPELESS, DXGI_FORMAT_R8G8_UNORM, DXGI_FORMAT_R8G8_UINT, "uint2", "0"),
TYPELESS("typeless R8: unorm seen as uint", DXGI_FORMAT_R8_TYPELESS, DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R8_UINT, "uint", "0"),
CASE(2, "stream output, rasterized too") { static const char k[] = "struct O { float4 p : SV_Position; float2 t : T; };\nO vs(uint id : SV_VertexID) { O o; o.t = float2(id == 1 ? 2 : 0, id == 2 ? 2 : 0); o.p = float4(o.t.x * 2 - 1, 1 - o.t.y * 2, 0.5, 1); return o; }\n"
    "[maxvertexcount(3)] void gs(triangle O i[3], inout TriangleStream<O> s) { for (uint k = 0; k < 3; ++k) s.Append(i[k]); }\nfloat4 ps(O o) : SV_Target { return float4(o.t, 0.25, 1); }\n"; Scene s(g, k); ID3DBlob *b = g.compile(k, "gs", "gs_5_0"); if (!b) return Bytes();
    const D3D11_SO_DECLARATION_ENTRY e[2] = {{0, "SV_Position", 0, 0, 4, 0}, {0, "T", 0, 0, 2, 0}}; const UINT stride = 24, off = 0; ID3D11GeometryShader *gs = nullptr;
    if (!g.hr(g.dev->CreateGeometryShaderWithStreamOutput(b->GetBufferPointer(), b->GetBufferSize(), e, 2, &stride, 1, 0, nullptr, &gs), "stream output")) return Bytes(); float init[24] = {}; ID3D11Buffer *o = g.buf(96, D3D11_BIND_STREAM_OUTPUT | D3D11_BIND_VERTEX_BUFFER, init);
    g.ctx->GSSetShader(gs, nullptr, 0); g.ctx->SOSetTargets(1, &o, &off); g.ctx->Draw(3, 0); ID3D11Buffer *none = nullptr; g.ctx->SOSetTargets(1, &none, &off); Bytes r = g.read(s.t, 4); append(r, g.read(o)); return r; }},
};

int main(int argc, char **argv) { return edges_main(argc, argv, kCases, ARRAYSIZE(kCases)); }
