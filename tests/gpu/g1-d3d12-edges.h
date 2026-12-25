/* SPDX-License-Identifier: GPL-2.0-or-later */
// What the Direct3D 12 comparison programs share: a small device wrapper with one root signature for
// everything, and the loop that runs each case on the GPU and on WARP and compares the bytes.
#pragma once
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

typedef std::vector<unsigned char> Bytes;
static const UINT N = 64;
static const float kGrey[4] = {0.2f, 0.4f, 0.6f, 0.8f};

// Root signature: 0 sixteen constants b0; 1 table: t0-t7, u0-u3, b1-b2 (views 0-13 of the heap from the
// base given); 2 CBV b3; 3 SRV t20; 4 UAV u20; 5 table of samplers s0-s1. Static: s2 linear wrap, s3 point clamp.
struct Gpu {
    ID3D12Device *dev = nullptr;
    ID3D12CommandQueue *queue = nullptr;
    ID3D12CommandAllocator *alloc = nullptr;
    ID3D12GraphicsCommandList *list = nullptr;
    ID3D12Fence *fence = nullptr;
    ID3D12DescriptorHeap *rtvs = nullptr, *dsvs = nullptr, *views = nullptr, *samplers = nullptr, *staging = nullptr;
    ID3D12RootSignature *rs = nullptr;
    HANDLE event = nullptr;
    UINT64 value = 0;
    UINT rtvStep = 0, dsvStep = 0, viewStep = 0, samplerStep = 0;
    std::vector<IUnknown *> kept;
    std::string error;

    bool hr(HRESULT r, const char *what)
    {
        if (SUCCEEDED(r)) return true;
        char t[160];
        std::snprintf(t, sizeof t, "%s 0x%08lx", what, (unsigned long)r);
        if (error.empty()) error = t;
        return false;
    }
    template <class T> T *keep(T *p) { if (p) kept.push_back(p); return p; }

    ID3D12DescriptorHeap *heap(D3D12_DESCRIPTOR_HEAP_TYPE type, UINT n, bool visible)
    {
        const D3D12_DESCRIPTOR_HEAP_DESC d = {type, n, visible ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        ID3D12DescriptorHeap *h = nullptr;
        hr(dev->CreateDescriptorHeap(&d, IID_PPV_ARGS(&h)), "heap");
        return keep(h);
    }
    ID3DBlob *compile(const char *src, const char *entry, const char *profile)
    {
        char old[16];   // SM50=1 in the environment: shader model 5.0
        std::snprintf(old, sizeof old, "%s", profile);
        if (std::getenv("SM50")) { old[5] = '0'; profile = old; }
        ID3DBlob *b = nullptr, *e = nullptr;
        if (FAILED(D3DCompile(src, std::strlen(src), "c", nullptr, nullptr, entry, profile, 0, 0, &b, &e))) {
            if (error.empty()) error = std::string("shader ") + entry + ": " + (e ? (const char *)e->GetBufferPointer() : "");
            return nullptr;
        }
        return keep(b);
    }
    static D3D12_SHADER_BYTECODE code(ID3DBlob *b) { return b ? D3D12_SHADER_BYTECODE{b->GetBufferPointer(), b->GetBufferSize()} : D3D12_SHADER_BYTECODE{}; }

    bool start()
    {
        const D3D12_COMMAND_QUEUE_DESC q = {};
        if (!hr(dev->CreateCommandQueue(&q, IID_PPV_ARGS(&queue)), "queue") ||
            !hr(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)), "allocator") ||
            !hr(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, IID_PPV_ARGS(&list)), "list") ||
            !hr(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "fence")) return false;
        event = CreateEventA(nullptr, FALSE, FALSE, nullptr);
        rtvs = heap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 32, false);
        dsvs = heap(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 8, false);
        views = heap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 128, true);
        staging = heap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 128, false);
        samplers = heap(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 16, true);
        rtvStep = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        dsvStep = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
        viewStep = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        samplerStep = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
        const D3D12_DESCRIPTOR_RANGE ranges[3] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 8, 0, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 4, 0, 0, 8}, {D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 2, 1, 0, 12}},
            sampler = {D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 2, 0, 0, 0};
        D3D12_ROOT_PARAMETER p[6] = {};
        p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS; p[0].Constants = {0, 0, 16};
        p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; p[1].DescriptorTable = {3, ranges};
        p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; p[2].Descriptor = {3, 0};
        p[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV; p[3].Descriptor = {20, 0};
        p[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV; p[4].Descriptor = {20, 0};
        p[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; p[5].DescriptorTable = {1, &sampler};
        D3D12_STATIC_SAMPLER_DESC s[2] = {};
        for (D3D12_STATIC_SAMPLER_DESC &d : s) { d.AddressU = d.AddressV = d.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP; d.MaxLOD = D3D12_FLOAT32_MAX; d.MaxAnisotropy = 1; d.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS; }
        s[0].Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR; s[0].ShaderRegister = 2;
        s[1].Filter = D3D12_FILTER_MIN_MAG_MIP_POINT; s[1].ShaderRegister = 3; s[1].AddressU = s[1].AddressV = s[1].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        const D3D12_ROOT_SIGNATURE_DESC d = {6, p, 2, s, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT | D3D12_ROOT_SIGNATURE_FLAG_ALLOW_STREAM_OUTPUT};
        rs = root(d);
        return error.empty();
    }
    ID3D12RootSignature *root(const D3D12_ROOT_SIGNATURE_DESC &d)
    {
        ID3DBlob *b = nullptr, *e = nullptr;
        ID3D12RootSignature *r = nullptr;
        if (hr(D3D12SerializeRootSignature(&d, D3D_ROOT_SIGNATURE_VERSION_1, &b, &e), "serialize"))
            hr(dev->CreateRootSignature(0, b->GetBufferPointer(), b->GetBufferSize(), IID_PPV_ARGS(&r)), "root signature");
        if (b) b->Release();
        return keep(r);
    }

    D3D12_CPU_DESCRIPTOR_HANDLE rtvAt(UINT i) { auto h = rtvs->GetCPUDescriptorHandleForHeapStart(); h.ptr += i * rtvStep; return h; }
    D3D12_CPU_DESCRIPTOR_HANDLE dsvAt(UINT i) { auto h = dsvs->GetCPUDescriptorHandleForHeapStart(); h.ptr += i * dsvStep; return h; }
    D3D12_CPU_DESCRIPTOR_HANDLE viewAt(UINT i) { auto h = views->GetCPUDescriptorHandleForHeapStart(); h.ptr += i * viewStep; return h; }
    D3D12_CPU_DESCRIPTOR_HANDLE stagingAt(UINT i) { auto h = staging->GetCPUDescriptorHandleForHeapStart(); h.ptr += i * viewStep; return h; }
    D3D12_GPU_DESCRIPTOR_HANDLE viewGpu(UINT i) { auto h = views->GetGPUDescriptorHandleForHeapStart(); h.ptr += i * viewStep; return h; }
    D3D12_CPU_DESCRIPTOR_HANDLE samplerAt(UINT i) { auto h = samplers->GetCPUDescriptorHandleForHeapStart(); h.ptr += i * samplerStep; return h; }
    D3D12_GPU_DESCRIPTOR_HANDLE samplerGpu(UINT i) { auto h = samplers->GetGPUDescriptorHandleForHeapStart(); h.ptr += i * samplerStep; return h; }

    ID3D12Resource *buf(UINT64 bytes, const void *data = nullptr, D3D12_HEAP_TYPE type = D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE)
    {
        const D3D12_HEAP_PROPERTIES h = {type, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 0, 0};
        const D3D12_RESOURCE_DESC d = {D3D12_RESOURCE_DIMENSION_BUFFER, 0, bytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, flags};
        ID3D12Resource *b = nullptr;
        const bool upload = type == D3D12_HEAP_TYPE_UPLOAD;
        hr(dev->CreateCommittedResource(&h, D3D12_HEAP_FLAG_NONE, &d, upload ? D3D12_RESOURCE_STATE_GENERIC_READ : type == D3D12_HEAP_TYPE_READBACK ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&b)), "buffer");
        void *p = nullptr;
        if (b && data && upload && hr(b->Map(0, nullptr, &p), "map")) { std::memcpy(p, data, bytes); b->Unmap(0, nullptr); }
        keep(b);
        if (b && data && type == D3D12_HEAP_TYPE_DEFAULT) {
            ID3D12Resource *from = buf(bytes, data);
            if (from) { bar(b, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST); list->CopyBufferRegion(b, 0, from, 0, bytes); bar(b, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON); }
        }
        return b;
    }
    // A buffer that shaders may write, with contents.
    ID3D12Resource *rw(UINT64 bytes, const void *data = nullptr)
    {
        const std::vector<char> zero(data ? 0 : bytes);
        ID3D12Resource *b = buf(bytes, data ? data : zero.data(), D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        if (b) bar(b, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        return b;
    }
    ID3D12Resource *tex(DXGI_FORMAT f, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state, UINT w = N, UINT h = N, UINT mips = 1, UINT layers = 1, UINT samples = 1,
                        D3D12_RESOURCE_DIMENSION dim = D3D12_RESOURCE_DIMENSION_TEXTURE2D)
    {
        const D3D12_HEAP_PROPERTIES p = {D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 0, 0};
        const D3D12_RESOURCE_DESC d = {dim, 0, w, h, (UINT16)layers, (UINT16)mips, f, {samples, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, flags};
        ID3D12Resource *t = nullptr;
        hr(dev->CreateCommittedResource(&p, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&t)), "texture");
        return keep(t);
    }
    void bar(ID3D12Resource *r, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after, UINT sub = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES)
    {
        if (!r || before == after) return;
        D3D12_RESOURCE_BARRIER b = {};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition = {r, sub, before, after};
        list->ResourceBarrier(1, &b);
    }
    void uavBar(ID3D12Resource *r) { D3D12_RESOURCE_BARRIER b = {}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; b.UAV.pResource = r; list->ResourceBarrier(1, &b); }

    // One subresource in state COPY_DEST from tightly packed rows.
    void fill(ID3D12Resource *t, UINT sub, const void *data, UINT rowBytes)
    {
        if (!t) return;
        const D3D12_RESOURCE_DESC d = t->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT f; UINT rows; UINT64 row, total;
        dev->GetCopyableFootprints(&d, sub, 1, 0, &f, &rows, &row, &total);
        ID3D12Resource *b = buf(total);
        char *p = nullptr;
        if (!b || !hr(b->Map(0, nullptr, (void **)&p), "map")) return;
        for (UINT z = 0; z < f.Footprint.Depth; ++z) for (UINT y = 0; y < rows; ++y) std::memcpy(p + (size_t)(z * rows + y) * f.Footprint.RowPitch, (const char *)data + (size_t)(z * rows + y) * rowBytes, (size_t)row);
        b->Unmap(0, nullptr);
        D3D12_TEXTURE_COPY_LOCATION to = {}, from = {};
        to.pResource = t; to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; to.SubresourceIndex = sub;
        from.pResource = b; from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; from.PlacedFootprint = f;
        list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    }
    // A texture for shaders: each texel of level m, layer l is value(x, y, z or l, m).
    ID3D12Resource *image(UINT w, UINT h, UINT mips, UINT layers, const std::function<UINT(UINT, UINT, UINT, UINT)> &value, DXGI_FORMAT f = DXGI_FORMAT_R8G8B8A8_UNORM, bool volume = false)
    {
        ID3D12Resource *t = tex(f, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, w, h, mips, layers, 1, volume ? D3D12_RESOURCE_DIMENSION_TEXTURE3D : D3D12_RESOURCE_DIMENSION_TEXTURE2D);
        for (UINT l = 0; l < (volume ? 1 : layers); ++l) for (UINT m = 0; m < mips; ++m) {
            const UINT mw = std::max(1u, w >> m), mh = std::max(1u, h >> m), md = volume ? std::max(1u, layers >> m) : 1;
            std::vector<UINT> d;
            for (UINT z = 0; z < md; ++z) for (UINT y = 0; y < mh; ++y) for (UINT x = 0; x < mw; ++x) d.push_back(value(x, y, volume ? z : l, m));
            fill(t, m + l * mips, d.data(), mw * 4);
        }
        bar(t, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
        return t;
    }

    // Send the commands so far and wait; the list goes on empty.
    bool go()
    {
        if (!hr(list->Close(), "close")) return false;
        ID3D12CommandList *l = list;
        queue->ExecuteCommandLists(1, &l);
        hr(queue->Signal(fence, ++value), "signal");
        hr(fence->SetEventOnCompletion(value, event), "wait");
        if (WaitForSingleObject(event, 20000) != WAIT_OBJECT_0 && error.empty()) error = "fence not signalled in 20 s";
        hr(dev->GetDeviceRemovedReason(), "device");
        hr(alloc->Reset(), "allocator reset");
        hr(list->Reset(alloc, nullptr), "list reset");
        return error.empty();
    }
    Bytes read(ID3D12Resource *t, D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_RENDER_TARGET, UINT sub = 0)
    {
        Bytes out;
        if (!t) return out;
        const D3D12_RESOURCE_DESC d = t->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT f = {}; UINT rows = 1; UINT64 row = d.Width, total = d.Width;
        const bool buffer = d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
        if (!buffer) dev->GetCopyableFootprints(&d, sub, 1, 0, &f, &rows, &row, &total);
        ID3D12Resource *b = buf(total, nullptr, D3D12_HEAP_TYPE_READBACK);
        bar(t, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
        if (buffer) list->CopyBufferRegion(b, 0, t, 0, total);
        else {
            D3D12_TEXTURE_COPY_LOCATION to = {}, from = {};
            from.pResource = t; from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; from.SubresourceIndex = sub;
            to.pResource = b; to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; to.PlacedFootprint = f;
            list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        }
        bar(t, D3D12_RESOURCE_STATE_COPY_SOURCE, state);
        if (!b || !go()) return out;
        const char *p = nullptr;
        if (!hr(b->Map(0, nullptr, (void **)&p), "map")) return out;
        const UINT depth = buffer ? 1 : f.Footprint.Depth, pitch = buffer ? (UINT)row : f.Footprint.RowPitch;
        for (UINT z = 0; z < depth; ++z) for (UINT y = 0; y < rows; ++y) { const char *q = p + (size_t)(z * rows + y) * pitch; out.insert(out.end(), q, q + row); }
        const D3D12_RANGE none = {0, 0};
        b->Unmap(0, &none);
        return out;
    }

    // Pipelines: the defaults draw to one RGBA8 target without depth, culling or blending.
    ID3D12PipelineState *pso(const char *src, const std::function<void(D3D12_GRAPHICS_PIPELINE_STATE_DESC &)> &change = {}, const char *stages = "vp")
    {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d = {};
        d.pRootSignature = rs;
        for (const char *s = stages; *s; ++s) {
            if (*s == 'v') d.VS = code(compile(src, "vs", "vs_5_1"));
            if (*s == 'p') d.PS = code(compile(src, "ps", "ps_5_1"));
            if (*s == 'g') d.GS = code(compile(src, "gs", "gs_5_1"));
            if (*s == 'h') d.HS = code(compile(src, "hs", "hs_5_1"));
            if (*s == 'd') d.DS = code(compile(src, "ds", "ds_5_1"));
        }
        if (!error.empty()) return nullptr;
        for (auto &b : d.BlendState.RenderTarget) { b.RenderTargetWriteMask = 15; b.SrcBlend = b.SrcBlendAlpha = D3D12_BLEND_ONE; b.DestBlend = b.DestBlendAlpha = D3D12_BLEND_ZERO; b.BlendOp = b.BlendOpAlpha = D3D12_BLEND_OP_ADD; b.LogicOp = D3D12_LOGIC_OP_NOOP; }
        d.SampleMask = ~0u;
        d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID; d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE; d.RasterizerState.DepthClipEnable = TRUE;
        d.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS; d.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        d.DepthStencilState.FrontFace = d.DepthStencilState.BackFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS};
        d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        d.NumRenderTargets = 1; d.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM; d.SampleDesc.Count = 1;
        if (change) change(d);
        ID3D12PipelineState *p = nullptr;
        hr(dev->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&p)), "pipeline");
        return keep(p);
    }
    ID3D12PipelineState *cs(const char *src, const char *entry = "cs", ID3D12RootSignature *with = nullptr)
    {
        D3D12_COMPUTE_PIPELINE_STATE_DESC d = {};
        d.pRootSignature = with ? with : rs;
        d.CS = code(compile(src, entry, "cs_5_1"));
        ID3D12PipelineState *p = nullptr;
        if (error.empty()) hr(dev->CreateComputePipelineState(&d, IID_PPV_ARGS(&p)), "compute pipeline");
        return keep(p);
    }
    void viewport(float x, float y, float w, float h, float from = 0, float to = 1) { const D3D12_VIEWPORT v = {x, y, w, h, from, to}; list->RSSetViewports(1, &v); }
    void scissor(LONG l, LONG t, LONG r, LONG b) { const D3D12_RECT s = {l, t, r, b}; list->RSSetScissorRects(1, &s); }
    void heaps() { ID3D12DescriptorHeap *h[2] = {views, samplers}; list->SetDescriptorHeaps(2, h); }
    // State of a new list for drawing to views 0..n-1 of the target heap.
    void begin(ID3D12PipelineState *p, UINT targets = 1, bool depth = false)
    {
        heaps();
        list->SetGraphicsRootSignature(rs);
        list->SetGraphicsRootDescriptorTable(1, viewGpu(0));
        list->SetGraphicsRootDescriptorTable(5, samplerGpu(0));
        if (p) list->SetPipelineState(p);
        const D3D12_CPU_DESCRIPTOR_HANDLE r = rtvAt(0), z = dsvAt(0);
        list->OMSetRenderTargets(targets, targets ? &r : nullptr, TRUE, depth ? &z : nullptr);
        viewport(0, 0, N, N);
        scissor(0, 0, N, N);
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    }
    void beginCompute(ID3D12PipelineState *p)
    {
        heaps();
        list->SetComputeRootSignature(rs);
        list->SetComputeRootDescriptorTable(1, viewGpu(0));
        list->SetComputeRootDescriptorTable(5, samplerGpu(0));
        if (p) list->SetPipelineState(p);
    }
    // An RGBA8 target of N x N at view i, cleared to grey.
    ID3D12Resource *target(UINT i = 0, DXGI_FORMAT f = DXGI_FORMAT_R8G8B8A8_UNORM, UINT samples = 1)
    {
        ID3D12Resource *t = tex(f, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, N, N, 1, 1, samples);
        if (t) { dev->CreateRenderTargetView(t, nullptr, rtvAt(i)); list->ClearRenderTargetView(rtvAt(i), kGrey, 0, nullptr); }
        return t;
    }
    ID3D12Resource *depth(DXGI_FORMAT f = DXGI_FORMAT_D32_FLOAT, UINT samples = 1, float z = 1, UINT8 s = 0)
    {
        ID3D12Resource *t = tex(f, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE, N, N, 1, 1, samples);
        const bool stencil = f == DXGI_FORMAT_D24_UNORM_S8_UINT || f == DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
        if (t) { dev->CreateDepthStencilView(t, nullptr, dsvAt(0)); list->ClearDepthStencilView(dsvAt(0), stencil ? D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL : D3D12_CLEAR_FLAG_DEPTH, z, s, 0, nullptr); }
        return t;
    }
    void constants(const std::vector<UINT> &v, bool compute = false) { if (compute) list->SetComputeRoot32BitConstants(0, (UINT)v.size(), v.data(), 0); else list->SetGraphicsRoot32BitConstants(0, (UINT)v.size(), v.data(), 0); }

    ~Gpu()
    {
        for (size_t i = kept.size(); i--;) kept[i]->Release();
        if (list) list->Release();
        if (alloc) alloc->Release();
        if (fence) fence->Release();
        if (queue) queue->Release();
        if (dev) dev->Release();
        if (event) CloseHandle(event);
    }
};

static UINT fl(float f) { UINT u; std::memcpy(&u, &f, 4); return u; }

struct Case { const char *name; int tolerance; Bytes (*run)(Gpu &); };
#define CASE(tolerance, name) {name, tolerance, [](Gpu &g) -> Bytes

static bool open(Gpu *g, bool warp)
{
    IDXGIFactory4 *f = nullptr;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&f)))) return false;
    IDXGIAdapter1 *a = nullptr;
    if (warp) f->EnumWarpAdapter(IID_PPV_ARGS(&a));
    else for (UINT i = 0; f->EnumAdapters1(i, &a) == S_OK; ++i) {
        DXGI_ADAPTER_DESC1 d;
        a->GetDesc1(&d);
        if (!(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && d.VendorId != 0x1414) break;
        a->Release(); a = nullptr;
    }
    const HRESULT r = a ? D3D12CreateDevice(a, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&g->dev)) : E_FAIL;
    if (a) a->Release();
    f->Release();
    return SUCCEEDED(r) && g->start();
}

static LONG WINAPI crashed(EXCEPTION_POINTERS *e)
{
    HMODULE m = nullptr; char name[MAX_PATH] = "?";
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)e->ExceptionRecord->ExceptionAddress, &m);
    if (m) GetModuleFileNameA(m, name, sizeof name);
    const char *base = std::strrchr(name, '\\');
    std::printf("FAIL crash 0x%08lx in %s + 0x%llx\n", e->ExceptionRecord->ExceptionCode, base ? base + 1 : name, (unsigned long long)((ULONG_PTR)e->ExceptionRecord->ExceptionAddress - (ULONG_PTR)m));
    std::fflush(stdout);
    // The 32-bit WARP of Windows 26100/26300 crashes by itself now and then (seen with EDGES_WARP=1, so without our
    // driver). Exit code 4 tells the parent to run the case again; the line above stays in the output.
    const bool ours = GetModuleHandleA("sunxi_gpu_d3d12.dll") || GetModuleHandleA("sunxi_gpu_umd.dll") || GetModuleHandleA("sunxi_gpu_d3d12_x86.dll") || GetModuleHandleA("sunxi_gpu_umd_x86.dll");
    std::printf("  our driver is %sloaded\n", ours ? "" : "not ");
    std::fflush(stdout);
    TerminateProcess(GetCurrentProcess(), base && !lstrcmpiA(base + 1, "d3d10warp.dll") ? 4 : 3);
    return EXCEPTION_EXECUTE_HANDLER;
}

static int one(const Case &c, bool dump)
{
    Gpu hw, warp;
    // EDGES_WARP=1: WARP on both sides, our driver is never opened. Tells a WARP fault from one of ours.
    if (!open(&hw, std::getenv("EDGES_WARP") != nullptr) || !open(&warp, true)) { std::printf("FAIL %-44s no device: %s%s\n", c.name, hw.error.c_str(), warp.error.c_str()); return 1; }
    const Bytes want = c.run(warp), got = c.run(hw);
    size_t bad = 0, first = 0; int most = 0;
    for (size_t i = 0; i < want.size() && i < got.size(); ++i) { const int d = std::abs((int)want[i] - got[i]); if (d > c.tolerance && !bad++) first = i; most = std::max(most, d); }
    if (!warp.error.empty()) { std::printf("skip %-44s WARP: %s\n", c.name, warp.error.c_str()); return 0; }
    const bool ok = hw.error.empty() && want.size() == got.size() && !want.empty() && !bad;
    if (ok) { std::printf("ok   %s\n", c.name); if (!dump) return 0; }
    else std::printf("FAIL %-44s %s%zu of %zu bytes differ (got %zu), most by %d, first at %zu: %d, want %d\n", c.name, hw.error.empty() ? "" : (hw.error + "; ").c_str(), bad, want.size(), got.size(), most, first,
                     first < got.size() ? got[first] : -1, first < want.size() ? want[first] : -1);
    for (size_t i = 0, n = 0; dump && i + 4 <= want.size() && i + 4 <= got.size() && n < 400; i += 4) {
        UINT a, b; std::memcpy(&a, &got[i], 4); std::memcpy(&b, &want[i], 4);
        if (a != b) { std::printf("  word %zu: %08x want %08x\n", i / 4, a, b); ++n; }
    }
    return !ok;
}

// Without arguments every case runs in a process of its own: a crash or a lost device costs one case.
static int run(const Case *cases, size_t n, int argc, char **argv)
{
    if (argc > 1) {
        SetUnhandledExceptionFilter(crashed);
        for (size_t i = 0; i < n; ++i) if (!std::strcmp(cases[i].name, argv[1])) { const int r = one(cases[i], argc > 2); std::fflush(stdout); TerminateProcess(GetCurrentProcess(), r); }
        std::printf("no such case\n");
        return 2;
    }
    HANDLE job = CreateJobObjectA(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limit = {};
    limit.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limit, sizeof limit);
    char self[MAX_PATH];
    GetModuleFileNameA(nullptr, self, sizeof self);
    // EDGES_CASE=TEXT: only cases with TEXT in the name. EDGES_REPEAT=N: each case N times.
    const char *only = std::getenv("EDGES_CASE"), *again = std::getenv("EDGES_REPEAT");
    const size_t times = again ? std::max(1, std::atoi(again)) : 1;
    size_t failed = 0, ran = 0;
    unsigned tries = 0;
    for (size_t k = 0; k < n * times; ++k) {
        const size_t i = k / times;
        if (only && !std::strstr(cases[i].name, only)) continue;
        ++ran;
        std::string line = std::string("\"") + self + "\" \"" + cases[i].name + "\"";
        STARTUPINFOA si = {}; si.cb = sizeof si; si.dwFlags = STARTF_USESTDHANDLES; si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE); si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
        PROCESS_INFORMATION pi = {};
        std::fflush(stdout);
        if (!CreateProcessA(nullptr, line.data(), nullptr, nullptr, TRUE, CREATE_SUSPENDED, nullptr, nullptr, &si, &pi)) return 2;
        AssignProcessToJobObject(job, pi.hProcess);
        ResumeThread(pi.hThread);
        DWORD code = 1;
        if (WaitForSingleObject(pi.hProcess, 40000) == WAIT_TIMEOUT) { TerminateProcess(pi.hProcess, 1); WaitForSingleObject(pi.hProcess, INFINITE); std::printf("FAIL %-44s no end in 40 s\n", cases[i].name); }
        else GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
        if (code == 4 && !std::getenv("EDGES_WARP") && ++tries < 8) { std::printf("  WARP crashed, the case runs again\n"); --k; --ran; continue; }
        tries = 0;
        failed += code != 0;
    }
    std::printf("%s d3d12 edges: %zu of %zu cases failed\n", failed ? "FAIL" : "PASS", failed, ran);
    return failed != 0;
}
