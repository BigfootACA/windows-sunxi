/* SPDX-License-Identifier: GPL-2.0-or-later */
// g1-d3d12-edges: uses of Direct3D 12 on the GPU and on WARP, compared byte by byte.
//
// usage: g1-d3d12-edges.exe [CASE [dump]]
//   aarch64-w64-mingw32-clang++ -O1 -static -s -o g1-d3d12-edges.exe g1-d3d12-edges.cpp -ld3d12 -ldxgi -ld3dcompiler_47 -luuid
#include "g1-d3d12-edges.h"

typedef ID3D12Resource Res;
typedef D3D12_GRAPHICS_PIPELINE_STATE_DESC Pso;
static const D3D12_RESOURCE_STATES RT = D3D12_RESOURCE_STATE_RENDER_TARGET, UA = D3D12_RESOURCE_STATE_UNORDERED_ACCESS, ALL = D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;

// A triangle over the whole target; b0 gives colours.
#define FULL "struct V { float4 p : SV_Position; float2 t : T; };\nV vs(uint i : SV_VertexID) { V v; v.t = float2(i == 1 ? 2 : 0, i == 2 ? 2 : 0); v.p = float4(v.t * float2(2, -2) + float2(-1, 1), 0.5, 1); return v; }\n"
static const char kColor[] = "cbuffer B : register(b0) { float4 c[4]; };\n" FULL "float4 ps(V v) : SV_Target { return c[0]; }\n";
// Vertices: position, colour.
static const char kVertices[] = "struct V { float4 p : SV_Position; float4 c : C; };\nV vs(float3 p : P, float4 c : C, uint n : SV_InstanceID, uint i : SV_VertexID) { V v; v.p = float4(p.xy + n * float2(0.25, 0.125), p.z, 1); v.c = c + float4(0, i * 0.02, 0, 0); return v; }\nfloat4 ps(V v) : SV_Target { return v.c; }\n";
struct Vtx { float x, y, z; UINT c; };
static const Vtx kTri[12] = {{-1, 1, 0.25f, 0xff0000ff}, {0, 1, 0.25f, 0xff00ff00}, {-1, 0, 0.25f, 0xffff0000}, {0, 1, 0.5f, 0xff0000ff}, {0, 0, 0.5f, 0xff00ff00}, {-1, 0, 0.5f, 0xffff0000},
                             {-0.5f, 0.5f, 0.75f, 0x80ffffff}, {0.5f, 0.5f, 0.75f, 0x80ffff00}, {-0.5f, -0.5f, 0.75f, 0x8000ffff}, {0.5f, 0.5f, 0.1f, 0x40808080}, {0.5f, -0.5f, 0.1f, 0x40ff80ff}, {-0.5f, -0.5f, 0.1f, 0x4080ff80}};
static const D3D12_INPUT_ELEMENT_DESC kLayout[2] = {{"P", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}, {"C", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};
static void layout(Pso &d) { d.InputLayout = {kLayout, 2}; }
static void vertices(Gpu &g, Res *b, UINT bytes = sizeof kTri, UINT offset = 0) { const D3D12_VERTEX_BUFFER_VIEW v = {b->GetGPUVirtualAddress() + offset, bytes, 16}; g.list->IASetVertexBuffers(0, 1, &v); }
static std::vector<UINT> color(float r, float gr, float b, float a) { return {fl(r), fl(gr), fl(b), fl(a)}; }
static void append(Bytes &a, const Bytes &b) { a.insert(a.end(), b.begin(), b.end()); }
static UINT texel(UINT x, UINT y, UINT z, UINT m) { return 0xff000000u | (x * 16 & 255) | (y * 16 & 255) << 8 | ((z * 40 + m * 90) & 255) << 16; }

static const Case kCases[] = {
    CASE(1, "clear, whole and rectangles") {
        Res *t = g.target();
        const D3D12_RECT r[2] = {{4, 4, 20, 10}, {30, 40, 90, 70}};
        const float c[4] = {1, 0, 0.5f, 0};
        g.list->ClearRenderTargetView(g.rtvAt(0), c, 2, r);
        return g.read(t); }},
    CASE(1, "root constants, changed between draws") {
        ID3D12PipelineState *p = g.pso(kColor);
        Res *t = g.target();
        g.begin(p);
        for (int i = 0; i < 4; ++i) { g.scissor(i * 16, 0, i * 16 + 16, 64); g.list->SetGraphicsRoot32BitConstant(0, fl(i / 3.0f), i); g.list->DrawInstanced(3, 1, 0, 0); }
        return g.read(t); }},
    CASE(1, "root CBV and CBVs of the table, offsets") {
        ID3D12PipelineState *p = g.pso("cbuffer B1 : register(b1) { float4 a; };\ncbuffer B2 : register(b2) { float4 b; };\ncbuffer B3 : register(b3) { float4 c; };\n" FULL "float4 ps(V v) : SV_Target { return float4(a.x, b.y, c.z, v.p.x < 32 ? a.w : c.w); }\n");
        std::vector<float> d(1024);
        for (UINT i = 0; i < 1024; ++i) d[i] = (i / 64 + i % 4 * 0.25f) / 17;
        Res *b = g.buf(4096, d.data()), *t = g.target();
        const D3D12_CONSTANT_BUFFER_VIEW_DESC c1 = {b->GetGPUVirtualAddress() + 512, 256}, c2 = {b->GetGPUVirtualAddress() + 1024, 512};
        g.dev->CreateConstantBufferView(&c1, g.viewAt(12)); g.dev->CreateConstantBufferView(&c2, g.viewAt(13));
        g.begin(p);
        g.scissor(0, 0, 64, 32); g.list->SetGraphicsRootConstantBufferView(2, b->GetGPUVirtualAddress() + 2048); g.list->DrawInstanced(3, 1, 0, 0);
        g.scissor(0, 32, 64, 64); g.list->SetGraphicsRootConstantBufferView(2, b->GetGPUVirtualAddress() + 3840); g.list->DrawInstanced(3, 1, 0, 0);
        return g.read(t); }},
    CASE(2, "vertex buffer with offset, first vertex") {
        ID3D12PipelineState *p = g.pso(kVertices, layout);
        Res *b = g.buf(sizeof kTri, kTri), *t = g.target();
        g.begin(p); vertices(g, b, sizeof kTri - 48, 48);
        g.list->DrawInstanced(3, 1, 0, 0); g.list->DrawInstanced(3, 1, 3, 0);
        return g.read(t); }},
    CASE(2, "indexed 16 and 32 bit, base vertex, first index") {
        ID3D12PipelineState *p = g.pso(kVertices, layout);
        const UINT16 i16[12] = {9, 9, 0, 1, 2, 3, 4, 5, 0, 1, 2, 0}; const UINT i32[8] = {7, 0, 1, 2, 3, 4, 5, 1};
        Res *b = g.buf(sizeof kTri, kTri), *a = g.buf(sizeof i16, i16), *c = g.buf(sizeof i32, i32), *t = g.target();
        g.begin(p); vertices(g, b);
        D3D12_INDEX_BUFFER_VIEW v = {a->GetGPUVirtualAddress() + 4, 20, DXGI_FORMAT_R16_UINT};
        g.list->IASetIndexBuffer(&v); g.list->DrawIndexedInstanced(6, 1, 0, 0, 0);
        v = {c->GetGPUVirtualAddress(), 32, DXGI_FORMAT_R32_UINT};
        g.list->IASetIndexBuffer(&v); g.list->DrawIndexedInstanced(6, 1, 1, 6, 0);
        return g.read(t); }},
    CASE(2, "instances, step rate, first instance") {
        static const D3D12_INPUT_ELEMENT_DESC e[3] = {kLayout[0], kLayout[1], {"O", 0, DXGI_FORMAT_R32G32_FLOAT, 1, 0, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 2}};
        ID3D12PipelineState *p = g.pso("struct V { float4 p : SV_Position; float4 c : C; };\nV vs(float3 p : P, float4 c : C, float2 o : O, uint n : SV_InstanceID) { V v; v.p = float4(p.xy * 0.25 + o + float2(n * 0.2, 0), p.z, 1); v.c = c * (1 - n * 0.15); return v; }\nfloat4 ps(V v) : SV_Target { return v.c; }\n", [](Pso &d) { d.InputLayout = {e, 3}; });
        const float o[8] = {-0.5f, 0.5f, 0, 0, 0.25f, -0.5f, -0.75f, -0.75f};
        Res *b = g.buf(sizeof kTri, kTri), *c = g.buf(sizeof o, o), *t = g.target();
        g.begin(p);
        const D3D12_VERTEX_BUFFER_VIEW v[2] = {{b->GetGPUVirtualAddress(), sizeof kTri, 16}, {c->GetGPUVirtualAddress(), sizeof o, 8}};
        g.list->IASetVertexBuffers(0, 2, v);
        g.list->DrawInstanced(6, 5, 0, 1);
        return g.read(t); }},
    CASE(2, "strip with restart index, lines, points") {
        const UINT16 i[9] = {0, 1, 2, 0xffff, 6, 7, 8, 10, 0xffff};
        Res *b = g.buf(sizeof kTri, kTri), *a = g.buf(sizeof i, i), *t = g.target();
        ID3D12PipelineState *p = g.pso(kVertices, [](Pso &d) { layout(d); d.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFF; }),
            *q = g.pso(kVertices, [](Pso &d) { layout(d); d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT; });
        g.begin(p); vertices(g, b);
        const D3D12_INDEX_BUFFER_VIEW v = {a->GetGPUVirtualAddress(), 18, DXGI_FORMAT_R16_UINT};
        g.list->IASetIndexBuffer(&v); g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        g.list->DrawIndexedInstanced(9, 1, 0, 0, 0);
        g.list->SetPipelineState(q); g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_POINTLIST); g.list->DrawInstanced(12, 1, 0, 0);
        return g.read(t); }},
    CASE(2, "textures of the table, two bases, swizzle") {
        ID3D12PipelineState *p = g.pso("Texture2D a : register(t0); Texture2D b : register(t1); SamplerState s : register(s3);\n" FULL "float4 ps(V v) : SV_Target { return v.t.x < 0.5 ? a.SampleLevel(s, v.t * 2, 0) : b.SampleLevel(s, v.t, 1); }\n");
        Res *x = g.image(16, 16, 3, 1, texel), *y = g.image(16, 16, 3, 1, [](UINT x, UINT y, UINT, UINT m) { return texel(y, x, 3, m) ^ 0xffffff; }), *t = g.target();
        D3D12_SHADER_RESOURCE_VIEW_DESC d = {}; d.Format = DXGI_FORMAT_R8G8B8A8_UNORM; d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; d.Texture2D.MipLevels = 3;
        d.Shader4ComponentMapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(2, 0, 5, 1);
        g.dev->CreateShaderResourceView(x, nullptr, g.viewAt(0)); g.dev->CreateShaderResourceView(y, &d, g.viewAt(1));
        g.dev->CreateShaderResourceView(y, nullptr, g.viewAt(20)); g.dev->CreateShaderResourceView(x, &d, g.viewAt(21));
        g.begin(p); g.scissor(0, 0, 64, 32); g.list->DrawInstanced(3, 1, 0, 0);
        g.list->SetGraphicsRootDescriptorTable(1, g.viewGpu(20)); g.scissor(0, 32, 64, 64); g.list->DrawInstanced(3, 1, 0, 0);
        return g.read(t); }},
    CASE(3, "samplers of the table: border, mirror, bias, clamp of levels") {
        ID3D12PipelineState *p = g.pso("cbuffer B : register(b0) { float2 scale; float level; };\nTexture2D a : register(t0); SamplerState s0 : register(s0); SamplerState s1 : register(s1);\n" FULL "float4 ps(V v) : SV_Target { float2 t = v.t * scale - 0.75; return v.p.x < 32 ? a.SampleLevel(s0, t, level) : a.SampleLevel(s1, t, level); }\n");
        Res *x = g.image(16, 16, 5, 1, texel), *t = g.target();
        g.dev->CreateShaderResourceView(x, nullptr, g.viewAt(0));
        const D3D12_SAMPLER_DESC a = {D3D12_FILTER_MIN_MAG_MIP_POINT, D3D12_TEXTURE_ADDRESS_MODE_BORDER, D3D12_TEXTURE_ADDRESS_MODE_BORDER, D3D12_TEXTURE_ADDRESS_MODE_BORDER, 0, 1, D3D12_COMPARISON_FUNC_ALWAYS, {0, 0, 0, 1}, 0, 10},
            b = {D3D12_FILTER_MIN_MAG_POINT_MIP_LINEAR, D3D12_TEXTURE_ADDRESS_MODE_MIRROR, D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE, D3D12_TEXTURE_ADDRESS_MODE_WRAP, 0, 1, D3D12_COMPARISON_FUNC_ALWAYS, {}, 1, 1.5f};
        g.dev->CreateSampler(&a, g.samplerAt(4)); g.dev->CreateSampler(&b, g.samplerAt(5));
        g.begin(p); g.list->SetGraphicsRootDescriptorTable(5, g.samplerGpu(4));
        for (UINT i = 0; i < 4; ++i) { g.constants({fl(2.5f), fl(2.5f), fl(i * 0.75f)}); g.scissor(0, i * 16, 64, i * 16 + 16); g.list->DrawInstanced(3, 1, 0, 0); }
        return g.read(t); }},
    CASE(1, "array of textures, index in the shader") {
        ID3D12PipelineState *p = g.pso("Texture2D a[8] : register(t0);\n" FULL "float4 ps(V v) : SV_Target { uint i = (uint)v.p.x / 8; return a[NonUniformResourceIndex(i)].Load(int3((int2)v.p.xy & 15, 0)); }\n");
        Res *t = g.target();
        for (UINT i = 0; i < 8; ++i) g.dev->CreateShaderResourceView(g.image(16, 16, 1, 1, [i](UINT x, UINT y, UINT, UINT) { return texel(x, y ^ i, i, 0); }), nullptr, g.viewAt(i));
        g.begin(p); g.list->DrawInstanced(3, 1, 0, 0);
        return g.read(t); }},
    CASE(1, "null descriptors") {
        ID3D12PipelineState *p = g.pso("Texture2D a : register(t0); Buffer<float4> b : register(t1); StructuredBuffer<float4> c : register(t2); cbuffer B1 : register(b1) { float4 d; };\n" FULL "float4 ps(V v) : SV_Target { return a.Load(int3(1, 1, 0)) + b[3] + c[2] + d + float4(0.25, 0.5, 0.75, v.p.x / 64); }\n");
        D3D12_SHADER_RESOURCE_VIEW_DESC d = {}; d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        d.Format = DXGI_FORMAT_R8G8B8A8_UNORM; d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; d.Texture2D.MipLevels = 1; g.dev->CreateShaderResourceView(nullptr, &d, g.viewAt(0));
        d.ViewDimension = D3D12_SRV_DIMENSION_BUFFER; d.Buffer = {0, 16, 0, D3D12_BUFFER_SRV_FLAG_NONE}; g.dev->CreateShaderResourceView(nullptr, &d, g.viewAt(1));
        d.Format = DXGI_FORMAT_UNKNOWN; d.Buffer.StructureByteStride = 16; g.dev->CreateShaderResourceView(nullptr, &d, g.viewAt(2));
        const D3D12_CONSTANT_BUFFER_VIEW_DESC c = {0, 0}; g.dev->CreateConstantBufferView(&c, g.viewAt(12));
        Res *t = g.target(); g.begin(p); g.list->DrawInstanced(3, 1, 0, 0);
        return g.read(t); }},
    CASE(0, "descriptors copied between heaps") {
        ID3D12PipelineState *p = g.cs("Texture2D a[8] : register(t0); RWByteAddressBuffer o : register(u20);\n[numthreads(8, 1, 1)] void cs(uint i : SV_DispatchThreadID) { o.Store4(i * 16, a[i].Load(int3(i, 2, 0)) * 255); }\n");
        for (UINT i = 0; i < 8; ++i) g.dev->CreateShaderResourceView(g.image(16, 16, 1, 1, [i](UINT x, UINT y, UINT, UINT) { return texel(x, y, i, 0); }), nullptr, g.stagingAt(i * 2));
        for (UINT i = 0; i < 4; ++i) g.dev->CopyDescriptorsSimple(1, g.viewAt(i), g.stagingAt(14 - i * 4), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        const D3D12_CPU_DESCRIPTOR_HANDLE from[2] = {g.stagingAt(0), g.stagingAt(6)}, to = g.viewAt(4); const UINT n[2] = {1, 1}, all = 2;
        g.dev->CopyDescriptors(1, &to, &all, 2, from, n, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g.dev->CopyDescriptorsSimple(1, g.viewAt(6), g.stagingAt(4), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV); g.dev->CopyDescriptorsSimple(1, g.viewAt(7), g.stagingAt(8), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        Res *o = g.rw(256); g.beginCompute(p); g.list->SetComputeRootUnorderedAccessView(4, o->GetGPUVirtualAddress()); g.list->Dispatch(1, 1, 1);
        return g.read(o, UA); }},
    CASE(1, "depth test, functions and bounds") {
        Res *t = g.target(), *z = g.depth(DXGI_FORMAT_D32_FLOAT, 1, 0.5f);
        const D3D12_RECT r = {0, 0, 32, 32}; g.list->ClearDepthStencilView(g.dsvAt(0), D3D12_CLEAR_FLAG_DEPTH, 0.6f, 0, 1, &r);
        Res *b = g.buf(sizeof kTri, kTri);
        for (int i = 1; i <= 8; ++i) {
            ID3D12PipelineState *p = g.pso(kVertices, [i](Pso &d) { layout(d); d.DSVFormat = DXGI_FORMAT_D32_FLOAT; d.DepthStencilState.DepthEnable = TRUE; d.DepthStencilState.DepthFunc = (D3D12_COMPARISON_FUNC)i; d.DepthStencilState.DepthWriteMask = i & 1 ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO; });
            g.begin(p, 1, true); vertices(g, b); g.scissor(i * 8 - 8, 0, i * 8, 64); g.list->DrawInstanced(12, 1, 0, 0);
        }
        Bytes o = g.read(t); append(o, g.read(z, D3D12_RESOURCE_STATE_DEPTH_WRITE)); return o; }},
    CASE(1, "stencil, front and back, reference") {
        Res *t = g.target(), *z = g.depth(DXGI_FORMAT_D24_UNORM_S8_UINT, 1, 0.5f, 3);
        Res *b = g.buf(sizeof kTri, kTri);
        for (int i = 0; i < 8; ++i) {
            ID3D12PipelineState *p = g.pso(kVertices, [i](Pso &d) { layout(d); d.DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT; D3D12_DEPTH_STENCIL_DESC &s = d.DepthStencilState; s.DepthEnable = TRUE; s.StencilEnable = TRUE; s.StencilReadMask = 0x7f; s.StencilWriteMask = i & 1 ? 0xff : 0x3c;
                s.FrontFace = {(D3D12_STENCIL_OP)(1 + i), (D3D12_STENCIL_OP)(1 + (i + 3) % 8), (D3D12_STENCIL_OP)(1 + (i + 5) % 8), D3D12_COMPARISON_FUNC_LESS_EQUAL}; s.BackFace = {(D3D12_STENCIL_OP)(8 - i), D3D12_STENCIL_OP_REPLACE, D3D12_STENCIL_OP_INCR, D3D12_COMPARISON_FUNC_NOT_EQUAL}; d.RasterizerState.FrontCounterClockwise = i & 2; });
            g.begin(p, 1, true); vertices(g, b); g.list->OMSetStencilRef(i * 2); g.scissor(i * 8, 0, i * 8 + 8, 64); g.list->DrawInstanced(12, 1, 0, 0);
        }
        Bytes o = g.read(t); append(o, g.read(z, D3D12_RESOURCE_STATE_DEPTH_WRITE, 1)); return o; }},
    CASE(1, "depth as texture, read-only view") {
        Res *t = g.target(), *z = g.tex(DXGI_FORMAT_R32_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        D3D12_DEPTH_STENCIL_VIEW_DESC v = {DXGI_FORMAT_D32_FLOAT, D3D12_DSV_DIMENSION_TEXTURE2D, D3D12_DSV_FLAG_NONE, {}}; g.dev->CreateDepthStencilView(z, &v, g.dsvAt(1));
        v.Flags = D3D12_DSV_FLAG_READ_ONLY_DEPTH; g.dev->CreateDepthStencilView(z, &v, g.dsvAt(0));
        g.list->ClearDepthStencilView(g.dsvAt(1), D3D12_CLEAR_FLAG_DEPTH, 0.3f, 0, 0, nullptr); const D3D12_RECT r = {10, 10, 40, 50}; g.list->ClearDepthStencilView(g.dsvAt(1), D3D12_CLEAR_FLAG_DEPTH, 0.7f, 0, 1, &r);
        const D3D12_RESOURCE_STATES both = D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE; g.bar(z, D3D12_RESOURCE_STATE_DEPTH_WRITE, both);
        D3D12_SHADER_RESOURCE_VIEW_DESC d = {}; d.Format = DXGI_FORMAT_R32_FLOAT; d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; d.Texture2D.MipLevels = 1; d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; g.dev->CreateShaderResourceView(z, &d, g.viewAt(0));
        ID3D12PipelineState *p = g.pso("Texture2D a : register(t0);\n" FULL "float4 ps(V v) : SV_Target { return float4(a.Load(int3(v.p.xy, 0)).r, a.Load(int3(v.p.yx, 0)).r, 0, 1); }\n", [](Pso &d) { d.DSVFormat = DXGI_FORMAT_D32_FLOAT; d.DepthStencilState.DepthEnable = TRUE; d.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO; });
        g.begin(p, 1, true); g.list->DrawInstanced(3, 1, 0, 0);
        return g.read(t); }},
    CASE(2, "blend modes, two targets, write masks") {
        Res *a = g.target(0), *b = g.target(1);
        for (int i = 0; i < 8; ++i) {
            ID3D12PipelineState *p = g.pso("cbuffer B : register(b0) { float4 c[4]; };\n" FULL "struct O { float4 a : SV_Target0; float4 b : SV_Target1; }; O ps(V v) { O o; o.a = c[0]; o.b = c[0].wzyx; return o; }\n", [i](Pso &d) {
                static const D3D12_BLEND f[8] = {D3D12_BLEND_ONE, D3D12_BLEND_SRC_ALPHA, D3D12_BLEND_INV_SRC_ALPHA, D3D12_BLEND_DEST_ALPHA, D3D12_BLEND_BLEND_FACTOR, D3D12_BLEND_INV_BLEND_FACTOR, D3D12_BLEND_SRC_ALPHA_SAT, D3D12_BLEND_ZERO};
                d.NumRenderTargets = 2; d.RTVFormats[1] = DXGI_FORMAT_R8G8B8A8_UNORM; d.BlendState.IndependentBlendEnable = i & 1;
                d.BlendState.RenderTarget[0] = {TRUE, FALSE, f[i], f[(i + 3) % 8], (D3D12_BLEND_OP)(1 + i % 5), D3D12_BLEND_ONE, D3D12_BLEND_INV_SRC_ALPHA, D3D12_BLEND_OP_ADD, D3D12_LOGIC_OP_NOOP, (UINT8)(i == 5 ? 5 : 15)};
                d.BlendState.RenderTarget[1] = {i % 3 != 0, FALSE, D3D12_BLEND_DEST_COLOR, D3D12_BLEND_SRC_COLOR, D3D12_BLEND_OP_ADD, D3D12_BLEND_ZERO, D3D12_BLEND_ONE, D3D12_BLEND_OP_MAX, D3D12_LOGIC_OP_NOOP, (UINT8)(i == 3 ? 0 : 11)}; });
            const float factor[4] = {0.1f, 0.3f, 0.5f, 0.7f}; g.begin(p, 2); g.list->OMSetBlendFactor(factor); g.constants(color(0.9f, 0.3f, 0.6f, 0.4f)); g.scissor(i * 8, 0, i * 8 + 8, 64); g.list->DrawInstanced(3, 1, 0, 0);
        }
        Bytes o = g.read(a); append(o, g.read(b)); return o; }},
    CASE(2, "viewport, depth range, scissor empty") {
        Res *t = g.target(), *z = g.depth(), *b = g.buf(sizeof kTri, kTri);
        ID3D12PipelineState *p = g.pso(kVertices, [](Pso &d) { layout(d); d.DSVFormat = DXGI_FORMAT_D32_FLOAT; d.DepthStencilState.DepthEnable = TRUE; });
        g.begin(p, 1, true); vertices(g, b);
        g.viewport(8, 16, 32, 24, 0.25f, 0.75f); g.list->DrawInstanced(12, 1, 0, 0);
        g.viewport(-16, 30, 96, 40, 0.1f, 0.9f); g.scissor(10, 30, 60, 50); g.list->DrawInstanced(12, 1, 0, 0);
        g.scissor(5, 5, 5, 60); g.list->DrawInstanced(12, 1, 0, 0);
        Bytes o = g.read(t); append(o, g.read(z, D3D12_RESOURCE_STATE_DEPTH_WRITE)); return o; }},
    CASE(1, "cull, winding, wireframe off, depth clip off") {
        Res *t = g.target(), *b = g.buf(sizeof kTri, kTri);
        for (int i = 0; i < 6; ++i) {
            ID3D12PipelineState *p = g.pso(kVertices, [i](Pso &d) { layout(d); d.RasterizerState.CullMode = (D3D12_CULL_MODE)(1 + i % 3); d.RasterizerState.FrontCounterClockwise = i >= 3; d.RasterizerState.DepthClipEnable = FALSE; });
            g.begin(p); vertices(g, b); g.viewport(i % 3 * 20, i / 3 * 32, 20, 32); g.list->DrawInstanced(12, 1, 0, 0);
        }
        return g.read(t); }},
    CASE(1, "depth bias, slope, clamp") {
        Res *t = g.target(), *z = g.depth(DXGI_FORMAT_D32_FLOAT, 1, 0.5f);
        for (int i = 0; i < 8; ++i) {
            ID3D12PipelineState *p = g.pso("cbuffer B : register(b0) { float4 c[4]; };\nfloat4 vs(uint i : SV_VertexID) : SV_Position { float2 t = float2(i == 1 ? 2 : 0, i == 2 ? 2 : 0); return float4(t * float2(2, -2) + float2(-1, 1), 0.5 + (t.x - 0.5) * 0.02, 1); }\nfloat4 ps() : SV_Target { return c[0]; }\n", [i](Pso &d) { d.DSVFormat = DXGI_FORMAT_D32_FLOAT; d.DepthStencilState.DepthEnable = TRUE;
                static const int bias[8] = {0, -40000, 40000, 0, 0, -40000, -400000, 400000}; static const float slope[8] = {0, 0, 0, -8, 8, -8, 0, 0}, most[8] = {0, 0, 0, 0, 0, 0, -0.001f, 0.001f}; d.RasterizerState.DepthBias = bias[i]; d.RasterizerState.SlopeScaledDepthBias = slope[i]; d.RasterizerState.DepthBiasClamp = most[i]; });
            g.begin(p, 1, true); g.constants(color(i / 8.0f, 1, 0, 1)); g.scissor(0, i * 8, 64, i * 8 + 8); g.list->DrawInstanced(3, 1, 0, 0);
        }
        (void)z; return g.read(t); }},
    CASE(0, "compute: root UAV, root SRV, constants") {
        ID3D12PipelineState *p = g.cs("cbuffer B : register(b0) { uint k, m; }; StructuredBuffer<uint2> s : register(t20); RWStructuredBuffer<uint> o : register(u20);\n[numthreads(16, 2, 1)] void cs(uint3 i : SV_DispatchThreadID, uint3 r : SV_GroupID, uint n : SV_GroupIndex) { uint a = i.x + i.y * 48; o[a] = s[a & 31].x * k + s[a & 31].y + m + (r.x << 16) + (n << 24); }\n");
        std::vector<UINT> d(80); for (UINT i = 0; i < 80; ++i) d[i] = i * 7;
        Res *s = g.buf(320, d.data()), *o = g.rw(1024);
        g.beginCompute(p); g.constants({3, 1000}, true); g.list->SetComputeRootShaderResourceView(3, s->GetGPUVirtualAddress() + 64); g.list->SetComputeRootUnorderedAccessView(4, o->GetGPUVirtualAddress()); g.list->Dispatch(3, 2, 1);
        g.uavBar(o); g.constants({5}, true); g.list->SetComputeRootUnorderedAccessView(4, o->GetGPUVirtualAddress() + 768); g.list->Dispatch(1, 1, 1);
        return g.read(o, UA); }},
    CASE(0, "compute: typed, raw and structured views with offsets") {
        ID3D12PipelineState *p = g.cs("Buffer<float4> a : register(t0); ByteAddressBuffer b : register(t1); StructuredBuffer<uint3> c : register(t2); RWBuffer<uint> d : register(u0); RWByteAddressBuffer e : register(u1); RWStructuredBuffer<uint2> f : register(u2);\n[numthreads(16, 1, 1)] void cs(uint i : SV_DispatchThreadID) { d[i] = (uint)(a[i].x * 255) + (uint)(a[i].w * 255) * 256; e.Store(i * 4, b.Load(i * 4) ^ 0x5a5a5a5a); f[i] = c[i].zx; }\n");
        std::vector<UINT> v(256); for (UINT i = 0; i < 256; ++i) v[i] = i * 0x01030507u;
        Res *s = g.buf(1024, v.data()), *o = g.rw(1024);
        D3D12_SHADER_RESOURCE_VIEW_DESC r = {}; r.ViewDimension = D3D12_SRV_DIMENSION_BUFFER; r.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        r.Format = DXGI_FORMAT_R8G8B8A8_UNORM; r.Buffer = {8, 12, 0, D3D12_BUFFER_SRV_FLAG_NONE}; g.dev->CreateShaderResourceView(s, &r, g.viewAt(0));
        r.Format = DXGI_FORMAT_R32_TYPELESS; r.Buffer = {64, 10, 0, D3D12_BUFFER_SRV_FLAG_RAW}; g.dev->CreateShaderResourceView(s, &r, g.viewAt(1));
        r.Format = DXGI_FORMAT_UNKNOWN; r.Buffer = {5, 9, 12, D3D12_BUFFER_SRV_FLAG_NONE}; g.dev->CreateShaderResourceView(s, &r, g.viewAt(2));
        D3D12_UNORDERED_ACCESS_VIEW_DESC u = {}; u.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        u.Format = DXGI_FORMAT_R32_UINT; u.Buffer = {4, 14, 0, 0, D3D12_BUFFER_UAV_FLAG_NONE}; g.dev->CreateUnorderedAccessView(o, nullptr, &u, g.viewAt(8));
        u.Format = DXGI_FORMAT_R32_TYPELESS; u.Buffer = {64, 12, 0, 0, D3D12_BUFFER_UAV_FLAG_RAW}; g.dev->CreateUnorderedAccessView(o, nullptr, &u, g.viewAt(9));
        u.Format = DXGI_FORMAT_UNKNOWN; u.Buffer = {64, 11, 8, 0, D3D12_BUFFER_UAV_FLAG_NONE}; g.dev->CreateUnorderedAccessView(o, nullptr, &u, g.viewAt(10));
        g.beginCompute(p); g.list->Dispatch(1, 1, 1);
        return g.read(o, UA); }},
    CASE(0, "compute: append and consume counters") {
        ID3D12PipelineState *p = g.cs("AppendStructuredBuffer<uint> a : register(u0); RWStructuredBuffer<uint> b : register(u1);\n[numthreads(16, 1, 1)] void cs(uint i : SV_DispatchThreadID) { if (i % 3 == 0) a.Append(7); if (i & 1) b.IncrementCounter(); }\n");
        const UINT start[2] = {2, 9}; std::vector<UINT> c(2048); c[0] = start[0]; c[1024] = start[1];
        Res *a = g.rw(256), *b = g.rw(256), *n = g.rw(8192, c.data());
        D3D12_UNORDERED_ACCESS_VIEW_DESC u = {}; u.ViewDimension = D3D12_UAV_DIMENSION_BUFFER; u.Buffer = {0, 64, 4, 0, D3D12_BUFFER_UAV_FLAG_NONE}; g.dev->CreateUnorderedAccessView(a, n, &u, g.viewAt(8));
        u.Buffer.CounterOffsetInBytes = 4096; g.dev->CreateUnorderedAccessView(b, n, &u, g.viewAt(9));
        g.beginCompute(p); g.list->Dispatch(2, 1, 1);
        Bytes o = g.read(a, UA); append(o, g.read(n, UA)); return o; }},
    CASE(0, "compute: texture UAVs, array slice, level, volume") {
        ID3D12PipelineState *p = g.cs("RWTexture2D<unorm float4> a : register(u0); RWTexture2DArray<uint> b : register(u1); RWTexture3D<float> c : register(u2);\n[numthreads(8, 8, 1)] void cs(uint3 i : SV_DispatchThreadID) { a[i.xy] = float4(i.xy / 16.0, 0.5, 1); b[uint3(i.xy, i.z)] = i.x + i.y * 256 + i.z * 65536; c[i] = i.x + i.y * 0.5 + i.z * 100; }\n");
        Res *a = g.tex(DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, UA, 32, 32, 2), *b = g.tex(DXGI_FORMAT_R32_UINT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, UA, 16, 16, 1, 4), *c = g.tex(DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, UA, 16, 16, 1, 4, 1, D3D12_RESOURCE_DIMENSION_TEXTURE3D);
        D3D12_UNORDERED_ACCESS_VIEW_DESC u = {}; u.Format = DXGI_FORMAT_R8G8B8A8_UNORM; u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D; u.Texture2D.MipSlice = 1; g.dev->CreateUnorderedAccessView(a, nullptr, &u, g.viewAt(8));
        u.Format = DXGI_FORMAT_R32_UINT; u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY; u.Texture2DArray = {0, 1, 2, 0}; g.dev->CreateUnorderedAccessView(b, nullptr, &u, g.viewAt(9));
        u.Format = DXGI_FORMAT_R32_FLOAT; u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D; u.Texture3D = {0, 0, 4}; g.dev->CreateUnorderedAccessView(c, nullptr, &u, g.viewAt(10));
        g.beginCompute(p); g.list->Dispatch(2, 2, 2);
        Bytes o = g.read(a, UA, 1); append(o, g.read(b, UA, 1)); append(o, g.read(b, UA, 2)); return o; }},
    CASE(0, "volume UAV read back") {
        ID3D12PipelineState *p = g.cs("RWTexture3D<float> c : register(u2);\n[numthreads(8, 8, 1)] void cs(uint3 i : SV_DispatchThreadID) { c[i] = i.x + i.y * 0.5 + i.z * 100; }\n");
        Res *c = g.tex(DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, UA, 16, 16, 1, 4, 1, D3D12_RESOURCE_DIMENSION_TEXTURE3D);
        g.dev->CreateUnorderedAccessView(c, nullptr, nullptr, g.viewAt(10));
        g.beginCompute(p); g.list->Dispatch(2, 2, 4);
        return g.read(c, UA); }},
    CASE(0, "clear of UAVs, uint and float, rectangles") {
        Res *a = g.tex(DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, UA), *b = g.rw(1024);
        D3D12_UNORDERED_ACCESS_VIEW_DESC u = {}; u.ViewDimension = D3D12_UAV_DIMENSION_BUFFER; u.Format = DXGI_FORMAT_R32_UINT; u.Buffer = {16, 100, 0, 0, D3D12_BUFFER_UAV_FLAG_NONE};
        for (int i = 0; i < 2; ++i) { const D3D12_CPU_DESCRIPTOR_HANDLE h[2] = {i ? g.stagingAt(0) : g.viewAt(0), i ? g.stagingAt(1) : g.viewAt(1)}; g.dev->CreateUnorderedAccessView(a, nullptr, nullptr, h[0]); g.dev->CreateUnorderedAccessView(b, nullptr, &u, h[1]); }
        g.heaps();
        const float f[4] = {0.2f, 0.4f, 0.6f, 1}; const UINT v[4] = {0x12, 0x34, 0x56, 0x78}, w[4] = {0xcafe1234, 5, 6, 7}; const D3D12_RECT r = {8, 8, 40, 20};
        g.list->ClearUnorderedAccessViewFloat(g.viewGpu(0), g.stagingAt(0), a, f, 0, nullptr); g.uavBar(a);
        g.list->ClearUnorderedAccessViewUint(g.viewGpu(0), g.stagingAt(0), a, v, 1, &r);
        g.list->ClearUnorderedAccessViewUint(g.viewGpu(1), g.stagingAt(1), b, w, 0, nullptr);
        Bytes o = g.read(a, UA); append(o, g.read(b, UA)); return o; }},
    CASE(2, "ExecuteIndirect: draws with constants and count") {
        ID3D12PipelineState *p = g.pso("cbuffer B : register(b0) { float4 c; float2 o; };\nstruct V { float4 p : SV_Position; };\nV vs(float3 p : P, uint n : SV_InstanceID) { V v; v.p = float4(p.xy * 0.5 + o + n * 0.1, p.z, 1); return v; }\nfloat4 ps(V v) : SV_Target { return c; }\n", layout);
        D3D12_INDIRECT_ARGUMENT_DESC a[2] = {}; a[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT; a[0].Constant = {0, 0, 6}; a[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
        const D3D12_COMMAND_SIGNATURE_DESC d = {48, 2, a, 0}; ID3D12CommandSignature *s = nullptr; if (!g.hr(g.dev->CreateCommandSignature(&d, g.rs, IID_PPV_ARGS(&s)), "command signature")) return Bytes(); g.keep(s);
        struct A { float c[4], o[2]; UINT draw[4], pad[2]; } args[5]; for (UINT i = 0; i < 5; ++i) args[i] = {{i * 0.2f, 1 - i * 0.2f, 0.5f, 1}, {i * 0.4f - 0.8f, i * 0.3f - 0.6f}, {6, 1 + i % 2, i % 3 * 3, 0}, {}};
        const UINT count[2] = {9, 3}; Res *b = g.buf(sizeof kTri, kTri), *x = g.buf(sizeof args, args), *n = g.buf(8, count), *t = g.target();
        g.begin(p); vertices(g, b); g.list->ExecuteIndirect(s, 4, x, 48, n, 4); g.viewport(0, 0, 32, 32); g.list->ExecuteIndirect(s, 2, x, 0, nullptr, 0);
        return g.read(t); }},
    CASE(2, "ExecuteIndirect: indexed, vertex and index views") {
        ID3D12PipelineState *p = g.pso(kVertices, layout);
        D3D12_INDIRECT_ARGUMENT_DESC a[3] = {}; a[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW; a[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW; a[2].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
        struct A { D3D12_VERTEX_BUFFER_VIEW v; D3D12_INDEX_BUFFER_VIEW i; D3D12_DRAW_INDEXED_ARGUMENTS d; UINT pad; }; static_assert(sizeof(A) == 56, "layout");
        const D3D12_COMMAND_SIGNATURE_DESC d = {56, 3, a, 0}; ID3D12CommandSignature *s = nullptr; if (!g.hr(g.dev->CreateCommandSignature(&d, nullptr, IID_PPV_ARGS(&s)), "command signature")) return Bytes(); g.keep(s);
        const UINT16 i[6] = {0, 1, 2, 3, 4, 5}; Res *b = g.buf(sizeof kTri, kTri), *x = g.buf(12, i), *t = g.target();
        const A args[2] = {{{b->GetGPUVirtualAddress() + 96, 96, 16}, {x->GetGPUVirtualAddress(), 12, DXGI_FORMAT_R16_UINT}, {6, 1, 0, 0, 0}, 0}, {{b->GetGPUVirtualAddress(), sizeof kTri, 16}, {x->GetGPUVirtualAddress() + 6, 6, DXGI_FORMAT_R16_UINT}, {3, 2, 0, 0, 0}, 0}};
        Res *y = g.buf(sizeof args, args); g.begin(p); g.list->ExecuteIndirect(s, 2, y, 0, nullptr, 0);
        return g.read(t); }},
    CASE(0, "ExecuteIndirect: dispatch, arguments written by the GPU") {
        ID3D12PipelineState *w = g.cs("RWByteAddressBuffer o : register(u20);\n[numthreads(1, 1, 1)] void cs() { o.Store3(16, uint3(2, 3, 1)); o.Store3(28, uint3(1, 1, 2)); }\n"), *p = g.cs("RWByteAddressBuffer o : register(u20);\n[numthreads(4, 1, 1)] void cs(uint3 i : SV_DispatchThreadID) { uint x; o.InterlockedAdd((i.x + i.y * 8 + i.z * 32) * 4, i.x + 1, x); }\n");
        D3D12_INDIRECT_ARGUMENT_DESC a = {}; a.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH; const D3D12_COMMAND_SIGNATURE_DESC d = {12, 1, &a, 0}; ID3D12CommandSignature *s = nullptr; if (!g.hr(g.dev->CreateCommandSignature(&d, nullptr, IID_PPV_ARGS(&s)), "command signature")) return Bytes(); g.keep(s);
        Res *x = g.rw(256), *o = g.rw(512); g.beginCompute(w); g.list->SetComputeRootUnorderedAccessView(4, x->GetGPUVirtualAddress()); g.list->Dispatch(1, 1, 1); g.bar(x, UA, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
        g.list->SetPipelineState(p); g.list->SetComputeRootUnorderedAccessView(4, o->GetGPUVirtualAddress()); g.list->ExecuteIndirect(s, 2, x, 16, nullptr, 0);
        return g.read(o, UA); }},
    CASE(1, "copies between parts of textures and buffers") {
        Res *a = g.image(32, 32, 2, 2, texel), *t = g.target(); g.bar(a, ALL, D3D12_RESOURCE_STATE_COPY_SOURCE); g.bar(t, RT, D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_TEXTURE_COPY_LOCATION to = {}, from = {}; to.pResource = t; to.Type = from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; from.pResource = a;
        for (UINT i = 0; i < 4; ++i) { from.SubresourceIndex = i; const D3D12_BOX b = {i, 2, 0, i + 13, 15, 1}; g.list->CopyTextureRegion(&to, i * 16 + 1, i * 9, 0, &from, &b); }
        std::vector<UINT> d(4096); for (UINT i = 0; i < 4096; ++i) d[i] = i * 0x10203u | 0xff000000u;
        Res *u = g.buf(16384, d.data()); from.pResource = u; from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; from.PlacedFootprint = {512, {DXGI_FORMAT_R8G8B8A8_UNORM, 20, 10, 1, 256}}; const D3D12_BOX b = {3, 1, 0, 18, 9, 1}; g.list->CopyTextureRegion(&to, 40, 50, 0, &from, &b);
        g.bar(t, D3D12_RESOURCE_STATE_COPY_DEST, RT);
        Res *x = g.buf(1024, nullptr, D3D12_HEAP_TYPE_DEFAULT); g.bar(x, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST); g.list->CopyBufferRegion(x, 0, u, 0, 1024); g.list->CopyBufferRegion(x, 33, u, 1001, 301); g.bar(x, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        Bytes o = g.read(t); append(o, g.read(x, D3D12_RESOURCE_STATE_COMMON)); return o; }},
    CASE(1, "CopyResource of a mip chain, compressed texture") {
        std::vector<UINT> d(256); for (UINT i = 0; i < 256; ++i) d[i] = i * 0x9e3779b9u;
        Res *a = g.tex(DXGI_FORMAT_BC1_UNORM, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, 32, 32, 3), *b = g.tex(DXGI_FORMAT_BC1_UNORM, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, 32, 32, 3);
        for (UINT m = 0; m < 3; ++m) g.fill(a, m, d.data(), (32 >> m) / 4 * 8);
        g.bar(a, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE); g.list->CopyResource(b, a); g.bar(b, D3D12_RESOURCE_STATE_COPY_DEST, ALL); g.dev->CreateShaderResourceView(b, nullptr, g.viewAt(0));
        ID3D12PipelineState *p = g.pso("Texture2D a : register(t0);\n" FULL "float4 ps(V v) : SV_Target { uint m = (uint)v.p.x / 32 + (uint)v.p.y / 32; return a.Load(int3((uint2)v.p.xy % (32u >> m), m)); }\n");
        Res *t = g.target(); g.begin(p); g.list->DrawInstanced(3, 1, 0, 0);
        Bytes o = g.read(b, ALL, 0); append(o, g.read(b, ALL, 1)); append(o, g.read(t)); return o; }},
    CASE(0, "queries: occlusion and stream output, resolved") {
        const D3D12_QUERY_HEAP_DESC d = {D3D12_QUERY_HEAP_TYPE_OCCLUSION, 4, 0}; ID3D12QueryHeap *q = nullptr; if (!g.hr(g.dev->CreateQueryHeap(&d, IID_PPV_ARGS(&q)), "query heap")) return Bytes(); g.keep(q);
        ID3D12PipelineState *p = g.pso(kColor); Res *t = g.target(), *o = g.buf(64, nullptr, D3D12_HEAP_TYPE_DEFAULT); (void)t; g.bar(o, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        g.begin(p); g.constants(color(1, 1, 1, 1));
        for (UINT i = 0; i < 3; ++i) { g.list->BeginQuery(q, i == 2 ? D3D12_QUERY_TYPE_BINARY_OCCLUSION : D3D12_QUERY_TYPE_OCCLUSION, i); g.scissor(0, 0, 10 + i * 5, 7); g.list->DrawInstanced(3, 1, 0, 0); if (i) g.list->DrawInstanced(3, 1, 0, 0); g.list->EndQuery(q, i == 2 ? D3D12_QUERY_TYPE_BINARY_OCCLUSION : D3D12_QUERY_TYPE_OCCLUSION, i); }
        g.list->BeginQuery(q, D3D12_QUERY_TYPE_OCCLUSION, 3); g.list->EndQuery(q, D3D12_QUERY_TYPE_OCCLUSION, 3);
        g.list->ResolveQueryData(q, D3D12_QUERY_TYPE_OCCLUSION, 0, 2, o, 8); g.list->ResolveQueryData(q, D3D12_QUERY_TYPE_BINARY_OCCLUSION, 2, 1, o, 32); g.list->ResolveQueryData(q, D3D12_QUERY_TYPE_OCCLUSION, 3, 1, o, 48);
        g.bar(o, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE); Bytes r = g.read(o, D3D12_RESOURCE_STATE_COPY_SOURCE); for (UINT i = 0; i < 64 && r.size() == 64; ++i) if (i < 8 || (i >= 24 && i < 32) || i >= 40) if (i < 48 || i >= 56) r[i] = 0; return r; }},
    CASE(0, "predication") {
        const UINT64 v[2] = {0, 5}; Res *b = g.buf(16, v, D3D12_HEAP_TYPE_DEFAULT), *t = g.target(); g.bar(b, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_PREDICATION);
        ID3D12PipelineState *p = g.pso(kColor); g.begin(p); g.constants(color(1, 0, 0, 1));
        for (UINT i = 0; i < 4; ++i) { g.list->SetPredication(b, i / 2 * 8, i & 1 ? D3D12_PREDICATION_OP_NOT_EQUAL_ZERO : D3D12_PREDICATION_OP_EQUAL_ZERO); g.scissor(i * 16, 0, i * 16 + 12, 40); g.list->DrawInstanced(3, 1, 0, 0); }
        g.list->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO); g.scissor(0, 50, 64, 60); g.list->DrawInstanced(3, 1, 0, 0);
        return g.read(t); }},
    CASE(3, "4x samples: resolve, read of samples, sample mask") {
        Res *m = g.target(1, DXGI_FORMAT_R8G8B8A8_UNORM, 4), *t = g.target(), *b = g.buf(sizeof kTri, kTri), *r = g.target(2);
        ID3D12PipelineState *p = g.pso(kVertices, [](Pso &d) { layout(d); d.SampleDesc.Count = 4; }), *q = g.pso(kVertices, [](Pso &d) { layout(d); d.SampleDesc.Count = 4; d.SampleMask = 6; });
        g.begin(p); const D3D12_CPU_DESCRIPTOR_HANDLE h = g.rtvAt(1); g.list->OMSetRenderTargets(1, &h, FALSE, nullptr); vertices(g, b); g.list->DrawInstanced(9, 1, 0, 0); g.list->SetPipelineState(q); g.list->DrawInstanced(3, 1, 9, 0);
        g.bar(m, RT, D3D12_RESOURCE_STATE_RESOLVE_SOURCE); g.bar(r, RT, D3D12_RESOURCE_STATE_RESOLVE_DEST); g.list->ResolveSubresource(r, 0, m, 0, DXGI_FORMAT_R8G8B8A8_UNORM); g.bar(r, D3D12_RESOURCE_STATE_RESOLVE_DEST, RT); g.bar(m, D3D12_RESOURCE_STATE_RESOLVE_SOURCE, ALL);
        g.dev->CreateShaderResourceView(m, nullptr, g.viewAt(0)); ID3D12PipelineState *s = g.pso("Texture2DMS<float4> a : register(t0);\n" FULL "float4 ps(V v) : SV_Target { uint2 q = (uint2)v.p.xy; return a.Load(q / 2 + 16, (q.x & 1) + (q.y & 1) * 2); }\n");
        g.begin(s); g.list->DrawInstanced(3, 1, 0, 0);
        Bytes o = g.read(r); append(o, g.read(t)); return o; }},
    CASE(2, "geometry shader, primitive number, target slice") {
        Res *a = g.tex(DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, RT, N, N, 1, 3), *b = g.buf(sizeof kTri, kTri); g.dev->CreateRenderTargetView(a, nullptr, g.rtvAt(0)); g.list->ClearRenderTargetView(g.rtvAt(0), kGrey, 0, nullptr);
        ID3D12PipelineState *p = g.pso("struct V { float4 p : SV_Position; float4 c : C; };\nstruct G { float4 p : SV_Position; float4 c : C; uint s : SV_RenderTargetArrayIndex; };\nV vs(float3 p : P, float4 c : C) { V v; v.p = float4(p, 1); v.c = c; return v; }\n[maxvertexcount(6)] void gs(triangle V v[3], uint id : SV_PrimitiveID, inout TriangleStream<G> o) { for (uint k = 0; k < 2; ++k) { for (uint i = 0; i < 3; ++i) { G q; q.p = v[i].p + float4(k * 0.3, 0, 0, 0); q.c = v[i].c * (1 - id * 0.2); q.s = (id + k) % 3; o.Append(q); } o.RestartStrip(); } }\nfloat4 ps(G v) : SV_Target { return v.c; }\n", layout, "vpg");
        g.begin(p); vertices(g, b); g.list->DrawInstanced(12, 1, 0, 0);
        Bytes o = g.read(a, RT, 0); append(o, g.read(a, RT, 1)); append(o, g.read(a, RT, 2)); return o; }},
    CASE(3, "tessellation, quad patch") {
        ID3D12PipelineState *p = g.pso("struct C { float2 p : P; };\nC vs(uint i : SV_VertexID) { C c; c.p = float2(i & 1 ? 0.8 : -0.8, i & 2 ? -0.79 : 0.8); return c; }\nstruct K { float e[4] : SV_TessFactor; float i[2] : SV_InsideTessFactor; };\nK pc(InputPatch<C, 4> q) { K k; k.e[0] = 3; k.e[1] = 5; k.e[2] = 2; k.e[3] = 4; k.i[0] = 4; k.i[1] = 3; return k; }\n[domain(\"quad\")][partitioning(\"integer\")][outputtopology(\"triangle_cw\")][outputcontrolpoints(4)][patchconstantfunc(\"pc\")] C hs(InputPatch<C, 4> q, uint i : SV_OutputControlPointID) { return q[i]; }\nstruct V { float4 p : SV_Position; float2 u : U; };\n[domain(\"quad\")] V ds(K k, float2 u : SV_DomainLocation, const OutputPatch<C, 4> q) { V v; v.p = float4(lerp(lerp(q[0].p, q[1].p, u.x), lerp(q[2].p, q[3].p, u.x), u.y), 0.5, 1); v.p.y += u.x * u.y * 0.8; v.u = u; return v; }\nfloat4 ps(V v) : SV_Target { return float4(v.u, 0, 1); }\n", [](Pso &d) { d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH; }, "vphd");
        Res *t = g.target(); g.begin(p); g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_4_CONTROL_POINT_PATCHLIST); g.list->DrawInstanced(4, 1, 0, 0);
        return g.read(t); }},
    CASE(0, "stream output with its counter") {
        static const D3D12_SO_DECLARATION_ENTRY e[2] = {{0, "SV_Position", 0, 0, 4, 0}, {0, "C", 0, 1, 2, 0}}; static const UINT stride = 24;
        ID3D12PipelineState *p = g.pso(kVertices, [](Pso &d) { layout(d); d.StreamOutput = {e, 2, &stride, 1, D3D12_SO_NO_RASTERIZED_STREAM}; d.PS = {}; d.NumRenderTargets = 0; d.RTVFormats[0] = DXGI_FORMAT_UNKNOWN; }, "v");
        Res *b = g.buf(sizeof kTri, kTri), *o = g.buf(1024, std::vector<char>(1024).data(), D3D12_HEAP_TYPE_DEFAULT); g.bar(o, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_STREAM_OUT);
        g.begin(p, 0); vertices(g, b); const D3D12_STREAM_OUTPUT_BUFFER_VIEW v = {o->GetGPUVirtualAddress() + 16, 720, o->GetGPUVirtualAddress()}; g.list->SOSetTargets(0, 1, &v); g.list->DrawInstanced(6, 1, 0, 0); g.list->DrawInstanced(3, 2, 6, 0); g.list->SOSetTargets(0, 1, nullptr);
        return g.read(o, D3D12_RESOURCE_STATE_STREAM_OUT); }},
    CASE(2, "bundle inherits state") {
        ID3D12PipelineState *p = g.pso(kColor); ID3D12CommandAllocator *a = nullptr; ID3D12GraphicsCommandList *l = nullptr;
        if (!g.hr(g.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_BUNDLE, IID_PPV_ARGS(&a)), "bundle allocator") || !g.hr(g.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_BUNDLE, a, p, IID_PPV_ARGS(&l)), "bundle")) return Bytes(); g.keep(a); g.keep(l);
        l->SetGraphicsRootSignature(g.rs); l->SetGraphicsRoot32BitConstant(0, fl(1), 1); l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST); l->DrawInstanced(3, 1, 0, 0); if (!g.hr(l->Close(), "bundle close")) return Bytes();
        Res *t = g.target(); g.begin(p); g.constants(color(0.5f, 0, 0.25f, 1));
        for (UINT i = 0; i < 3; ++i) { g.list->SetGraphicsRoot32BitConstant(0, fl(i * 0.5f), 0); g.scissor(i * 20, 0, i * 20 + 18, 64); g.list->ExecuteBundle(l); }
        return g.read(t); }},
    CASE(2, "target formats: sRGB, float, 10 bit, integer") {
        static const DXGI_FORMAT f[5] = {DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_R32G32_FLOAT, DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R16_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM}; Bytes o;
        for (int i = 0; i < 5; ++i) { ID3D12PipelineState *p = g.pso(FULL "float4 ps(V v) : SV_Target { return float4(v.p.x / 64, v.p.y / 64, 0.3, 0.6); }\n", [i](Pso &d) { d.RTVFormats[0] = f[i]; }); Res *t = g.target(0, f[i]); g.begin(p); g.scissor(0, 0, 64, 50); g.list->DrawInstanced(3, 1, 0, 0); append(o, g.read(t)); }
        ID3D12PipelineState *p = g.pso(FULL "uint2 ps(V v) : SV_Target { return uint2(v.p.x * 1000, v.p.y); }\n", [](Pso &d) { d.RTVFormats[0] = DXGI_FORMAT_R16G16_UINT; }); Res *t = g.tex(DXGI_FORMAT_R16G16_UINT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, RT); g.dev->CreateRenderTargetView(t, nullptr, g.rtvAt(0)); const float c[4] = {7, 9, 0, 0}; g.list->ClearRenderTargetView(g.rtvAt(0), c, 0, nullptr);
        g.begin(p); g.scissor(0, 0, 64, 50); g.list->DrawInstanced(3, 1, 0, 0); append(o, g.read(t)); return o; }},
    CASE(2, "render to a level and slice, then sample") {
        Res *a = g.tex(DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, RT, 64, 64, 3, 2); D3D12_RENDER_TARGET_VIEW_DESC v = {}; v.Format = DXGI_FORMAT_R8G8B8A8_UNORM; v.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
        ID3D12PipelineState *p = g.pso(FULL "cbuffer B : register(b0) { float4 c; };\nfloat4 ps(V v) : SV_Target { return c * float4(frac(v.p.x / 16), 1, 1, 1); }\n"), *q = g.pso("Texture2DArray a : register(t0); SamplerState s : register(s3);\n" FULL "float4 ps(V v) : SV_Target { return a.SampleLevel(s, float3(v.t, v.p.y < 32 ? 0 : 1), (uint)v.p.x / 22); }\n");
        for (UINT i = 0; i < 6; ++i) { v.Texture2DArray = {i % 3, i / 3, 1, 0}; g.dev->CreateRenderTargetView(a, &v, g.rtvAt(4 + i)); g.begin(p); const D3D12_CPU_DESCRIPTOR_HANDLE h = g.rtvAt(4 + i); g.list->OMSetRenderTargets(1, &h, FALSE, nullptr); g.viewport(0, 0, 64 >> i % 3, 64 >> i % 3); g.constants(color(1, i / 6.0f, 1 - i / 6.0f, 1)); g.list->DrawInstanced(3, 1, 0, 0); }
        for (UINT i = 0; i < 6; ++i) g.bar(a, RT, ALL, i);
        g.dev->CreateShaderResourceView(a, nullptr, g.viewAt(0)); Res *t = g.target(); g.begin(q); g.list->DrawInstanced(3, 1, 0, 0);
        return g.read(t); }},
    CASE(1, "SV_Depth, discard, coverage, UAV in a pixel shader") {
        Res *t = g.target(), *z = g.depth(), *u = g.rw(1024);
        ID3D12PipelineState *p = g.pso("RWByteAddressBuffer o : register(u20);\n" FULL "float4 ps(V v, out float z : SV_Depth) : SV_Target { uint x; uint2 q = (uint2)v.p.xy; if ((q.x ^ q.y) & 4) discard; o.InterlockedAdd((q.y / 8 * 8 + q.x / 8) * 4, 1, x); z = v.p.x / 64; return float4(v.t, 1, 1); }\n", [](Pso &d) { d.DSVFormat = DXGI_FORMAT_D32_FLOAT; d.DepthStencilState.DepthEnable = TRUE; });
        g.begin(p, 1, true); g.list->SetGraphicsRootUnorderedAccessView(4, u->GetGPUVirtualAddress()); g.list->DrawInstanced(3, 1, 0, 0);
        Bytes o = g.read(t); append(o, g.read(z, D3D12_RESOURCE_STATE_DEPTH_WRITE)); append(o, g.read(u, UA)); return o; }},
    CASE(2, "cube map and cube array") {
        Res *a = g.image(8, 8, 1, 12, [](UINT x, UINT y, UINT z, UINT) { return 0xff000000u | (z * 20) | (x * 30) << 8 | (y * 30) << 16; }), *t = g.target(); D3D12_SHADER_RESOURCE_VIEW_DESC d = {}; d.Format = DXGI_FORMAT_R8G8B8A8_UNORM; d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE; d.TextureCube = {0, 1, 0}; g.dev->CreateShaderResourceView(a, &d, g.viewAt(0)); d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBEARRAY; d.TextureCubeArray = {0, 1, 0, 2, 0}; g.dev->CreateShaderResourceView(a, &d, g.viewAt(1));
        ID3D12PipelineState *p = g.pso("TextureCube a : register(t0); TextureCubeArray b : register(t1); SamplerState s : register(s3);\n" FULL "float4 ps(V v) : SV_Target { float2 q = frac(v.p.xy / float2(21.4, 32)) * 1.9 - 0.95; uint f = (uint)(v.p.x / 21.4) + (uint)v.p.y / 32 * 3; float3 d = f == 0 ? float3(1, q) : f == 1 ? float3(-1, q) : f == 2 ? float3(q.x, 1, q.y) : f == 3 ? float3(q.x, -1, q.y) : f == 4 ? float3(q, 1) : float3(q, -1); return ((uint)v.p.x & 1) ? a.SampleLevel(s, d, 0) : b.SampleLevel(s, float4(d, 1), 0); }\n");
        g.begin(p); g.list->DrawInstanced(3, 1, 0, 0);
        return g.read(t); }},
    CASE(0, "WriteBufferImmediate, UAV barrier order") {
        ID3D12PipelineState *p = g.cs("RWStructuredBuffer<uint> o : register(u20);\n[numthreads(64, 1, 1)] void cs(uint i : SV_DispatchThreadID) { o[i] = o[i] * 3 + i; }\n"); Res *o = g.rw(512); g.beginCompute(p); g.list->SetComputeRootUnorderedAccessView(4, o->GetGPUVirtualAddress());
        for (int i = 0; i < 6; ++i) { g.list->Dispatch(1, 1, 1); g.uavBar(o); }
        g.bar(o, UA, D3D12_RESOURCE_STATE_COPY_DEST); ID3D12GraphicsCommandList2 *l = nullptr; if (!g.hr(g.list->QueryInterface(IID_PPV_ARGS(&l)), "list 2")) return Bytes(); const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER w[2] = {{o->GetGPUVirtualAddress() + 400, 0x11223344}, {o->GetGPUVirtualAddress() + 408, 0x55667788}}; l->WriteBufferImmediate(2, w, nullptr); l->Release(); g.bar(o, D3D12_RESOURCE_STATE_COPY_DEST, UA);
        return g.read(o, UA); }},
    CASE(1, "placed textures that share memory") {
        const D3D12_HEAP_DESC h = {262144, {D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 0, 0}, 0, D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES}; ID3D12Heap *m = nullptr; if (!g.hr(g.dev->CreateHeap(&h, IID_PPV_ARGS(&m)), "heap")) return Bytes(); g.keep(m);
        const D3D12_RESOURCE_DESC d = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, N, N, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET}; Res *r[3] = {}; const UINT64 at[3] = {0, 65536, 0};
        for (int i = 0; i < 3; ++i) { if (!g.hr(g.dev->CreatePlacedResource(m, at[i], &d, RT, nullptr, IID_PPV_ARGS(&r[i])), "placed")) return Bytes(); g.keep(r[i]); g.dev->CreateRenderTargetView(r[i], nullptr, g.rtvAt(i)); }
        const float c[3][4] = {{1, 0, 0, 1}, {0, 1, 0, 1}, {0, 0, 1, 1}}; Bytes o; D3D12_RESOURCE_BARRIER b = {}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
        g.list->ClearRenderTargetView(g.rtvAt(0), c[0], 0, nullptr); g.list->ClearRenderTargetView(g.rtvAt(1), c[1], 0, nullptr); append(o, g.read(r[0])); b.Aliasing = {r[0], r[2]}; g.list->ResourceBarrier(1, &b); g.list->ClearRenderTargetView(g.rtvAt(2), c[2], 0, nullptr); append(o, g.read(r[2])); append(o, g.read(r[1])); return o; }},
    CASE(0, "compute queue and copy queue with fences") {
        ID3D12CommandQueue *q[2] = {}; ID3D12CommandAllocator *a[2] = {}; ID3D12GraphicsCommandList *l[2] = {}; const D3D12_COMMAND_LIST_TYPE type[2] = {D3D12_COMMAND_LIST_TYPE_COMPUTE, D3D12_COMMAND_LIST_TYPE_COPY};
        for (int i = 0; i < 2; ++i) { D3D12_COMMAND_QUEUE_DESC d = {}; d.Type = type[i]; if (!g.hr(g.dev->CreateCommandQueue(&d, IID_PPV_ARGS(&q[i])), "queue 2") || !g.hr(g.dev->CreateCommandAllocator(type[i], IID_PPV_ARGS(&a[i])), "allocator 2") || !g.hr(g.dev->CreateCommandList(0, type[i], a[i], nullptr, IID_PPV_ARGS(&l[i])), "list 2")) return Bytes(); g.keep(q[i]); g.keep(a[i]); g.keep(l[i]); }
        ID3D12PipelineState *p = g.cs("RWStructuredBuffer<uint> o : register(u20);\n[numthreads(64, 1, 1)] void cs(uint i : SV_DispatchThreadID) { o[i] = i * i + o[i]; }\n"); std::vector<UINT> v(64, 5); Res *u = g.buf(256, v.data()), *x = g.buf(256, nullptr, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS); if (!p) return Bytes();
        l[1]->CopyBufferRegion(x, 0, u, 0, 256); l[1]->Close(); l[0]->SetComputeRootSignature(g.rs); l[0]->SetPipelineState(p); l[0]->SetComputeRootUnorderedAccessView(4, x->GetGPUVirtualAddress()); l[0]->Dispatch(1, 1, 1); l[0]->Close();
        ID3D12Fence *f = nullptr; if (!g.hr(g.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f)), "fence 2")) return Bytes(); g.keep(f); ID3D12CommandList *c0 = l[0], *c1 = l[1];
        q[0]->Wait(f, 1); q[0]->ExecuteCommandLists(1, &c0); q[0]->Signal(f, 2); g.queue->Wait(f, 2); q[1]->ExecuteCommandLists(1, &c1); q[1]->Signal(f, 1);
        return g.read(x, D3D12_RESOURCE_STATE_COMMON); }},
    CASE(0, "lists wait for the CPU, the list object is used again") {
        ID3D12CommandQueue *q = nullptr; ID3D12GraphicsCommandList *l = nullptr; ID3D12Fence *a = nullptr, *b = nullptr; D3D12_COMMAND_QUEUE_DESC d = {}; d.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
        ID3D12PipelineState *p = g.cs("cbuffer B : register(b0) { uint k; };\nRWStructuredBuffer<uint> o : register(u20);\n[numthreads(64, 1, 1)] void cs(uint i : SV_DispatchThreadID) { o[i] = o[i] * 3 + k * i + 1; }\n"); Res *u = g.rw(256); if (!p) return Bytes();
        if (!g.hr(g.dev->CreateCommandQueue(&d, IID_PPV_ARGS(&q)), "queue 2") || !g.hr(g.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&a)), "fence 2") || !g.hr(g.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&b)), "fence 3")) return Bytes();
        g.keep(q); g.keep(a); g.keep(b);
        for (UINT i = 0; i < 12; ++i) {
            ID3D12CommandAllocator *m = nullptr; if (!g.hr(g.dev->CreateCommandAllocator(d.Type, IID_PPV_ARGS(&m)), "allocator 2")) return Bytes(); g.keep(m);
            if (!l) { if (!g.hr(g.dev->CreateCommandList(0, d.Type, m, p, IID_PPV_ARGS(&l)), "list 2")) return Bytes(); g.keep(l); } else l->Reset(m, p);
            l->SetComputeRootSignature(g.rs); l->SetComputeRoot32BitConstant(0, i + 1, 0); l->SetComputeRootUnorderedAccessView(4, u->GetGPUVirtualAddress()); l->Dispatch(1, 1, 1); l->Close();
            ID3D12CommandList *c = l; if (i % 3 != 2) q->Wait(a, i + 1); q->ExecuteCommandLists(1, &c); q->Signal(b, i + 1);
        }
        const bool early = b->GetCompletedValue() != 0; a->Signal(5); a->Signal(12); g.queue->Wait(b, 12);
        Bytes o = g.read(u, UA); o.push_back(early); return o; }},
    CASE(0, "copy queue waits, then the compute queue signals") {
        ID3D12CommandQueue *q[2] = {}; ID3D12CommandAllocator *a[2] = {}; ID3D12GraphicsCommandList *l[2] = {}; const D3D12_COMMAND_LIST_TYPE type[2] = {D3D12_COMMAND_LIST_TYPE_COMPUTE, D3D12_COMMAND_LIST_TYPE_COPY};
        for (int i = 0; i < 2; ++i) { D3D12_COMMAND_QUEUE_DESC d = {}; d.Type = type[i]; if (!g.hr(g.dev->CreateCommandQueue(&d, IID_PPV_ARGS(&q[i])), "queue 2") || !g.hr(g.dev->CreateCommandAllocator(type[i], IID_PPV_ARGS(&a[i])), "allocator 2") || !g.hr(g.dev->CreateCommandList(0, type[i], a[i], nullptr, IID_PPV_ARGS(&l[i])), "list 2")) return Bytes(); g.keep(q[i]); g.keep(a[i]); g.keep(l[i]); }
        ID3D12PipelineState *p = g.cs("RWStructuredBuffer<uint> o : register(u20);\n[numthreads(64, 1, 1)] void cs(uint i : SV_DispatchThreadID) { o[i] = i * i + o[i]; }\n"); std::vector<UINT> v(64, 5); Res *x = g.buf(256, nullptr, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS), *y = g.buf(256, v.data(), D3D12_HEAP_TYPE_DEFAULT); if (!p) return Bytes();
        l[1]->CopyBufferRegion(y, 0, x, 0, 256); l[1]->Close(); l[0]->SetComputeRootSignature(g.rs); l[0]->SetPipelineState(p); l[0]->SetComputeRootUnorderedAccessView(4, x->GetGPUVirtualAddress()); l[0]->Dispatch(1, 1, 1); l[0]->Close();
        ID3D12Fence *f = nullptr; if (!g.hr(g.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f)), "fence 2")) return Bytes(); g.keep(f); ID3D12CommandList *c0 = l[0], *c1 = l[1];
        q[1]->Wait(f, 1); q[1]->ExecuteCommandLists(1, &c1); q[1]->Signal(f, 2); q[0]->ExecuteCommandLists(1, &c0); q[0]->Signal(f, 1); g.queue->Wait(f, 2);
        return g.read(y, D3D12_RESOURCE_STATE_COMMON); }},
};

int main(int argc, char **argv) { return run(kCases, sizeof kCases / sizeof *kCases, argc, argv); }
