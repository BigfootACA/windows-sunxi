/* SPDX-License-Identifier: GPL-2.0-or-later */
// Headless D3D12 differential tests. Default: hardware vs WARP. --warp: two
// independent WARP runs. --debug enables SDK layers before device creation.
// A case name selects one test. No presentation or adapter reconfiguration.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <dxgi1_4.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;
using Bytes = std::vector<BYTE>;
using Resource = ID3D12Resource;
using State = D3D12_RESOURCE_STATES;
using Flags = D3D12_RESOURCE_FLAGS;
using Format = DXGI_FORMAT;
using std::string;
constexpr UINT N = 16;
constexpr Format rgba = DXGI_FORMAT_R8G8B8A8_UNORM;
constexpr State copySrc = D3D12_RESOURCE_STATE_COPY_SOURCE, copyDst = D3D12_RESOURCE_STATE_COPY_DEST;
constexpr State render = D3D12_RESOURCE_STATE_RENDER_TARGET, unordered = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
constexpr State depthWrite = D3D12_RESOURCE_STATE_DEPTH_WRITE;
constexpr Flags allowRT = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
constexpr Flags allowDS = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
constexpr Flags allowUA = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

static void check(HRESULT hr, const char *what)
{
    if (SUCCEEDED(hr)) return;
    char s[192];
    std::snprintf(s, sizeof s, "%s 0x%08lx", what, (unsigned long)hr);
    throw std::runtime_error(s);
}

static D3D12_SHADER_BYTECODE shader(const string &src, const char *profile)
{
    static std::map<string, ComPtr<ID3DBlob>> cache;
    auto &b = cache[profile + src];
    if (!b) {
        ComPtr<ID3DBlob> err;
        HRESULT hr = D3DCompile(src.data(), src.size(), "edges", nullptr, nullptr, "main",
                                profile, D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, &b, &err);
        if (FAILED(hr) && err) throw std::runtime_error((const char *)err->GetBufferPointer());
        check(hr, "D3DCompile");
    }
    return {b->GetBufferPointer(), b->GetBufferSize()};
}

struct Gpu {
    ComPtr<ID3D12Device> dev;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12InfoQueue> info;
    UINT64 serial = 0;

    explicit Gpu(bool warp) {
        ComPtr<IDXGIFactory4> f;
        ComPtr<IDXGIAdapter1> a;
        check(CreateDXGIFactory1(IID_PPV_ARGS(&f)), "DXGI");
        if (warp) check(f->EnumWarpAdapter(IID_PPV_ARGS(&a)), "WARP adapter");
        else {
            for (UINT i = 0; f->EnumAdapters1(i, &a) == S_OK; ++i) {
                DXGI_ADAPTER_DESC1 desc = {};
                check(a->GetDesc1(&desc), "adapter");
                if (!(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && desc.VendorId != 0x1414 &&
                    SUCCEEDED(D3D12CreateDevice(a.Get(), D3D_FEATURE_LEVEL_11_0,
                                                __uuidof(ID3D12Device), nullptr))) break;
                a.Reset();
            }
            if (!a) throw std::runtime_error("no hardware adapter");
        }
        check(D3D12CreateDevice(a.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)), "D3D12CreateDevice");
        dev.As(&info);
        D3D12_COMMAND_QUEUE_DESC q = {};
        check(dev->CreateCommandQueue(&q, IID_PPV_ARGS(&queue)), "queue");
        check(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "fence");

        // Version 1.0 descriptor tables retain view bounds. Never issue an
        // out-of-bounds access through an unbounded root GPU address.
        D3D12_DESCRIPTOR_RANGE ranges[4] = {};
        D3D12_ROOT_PARAMETER args[5] = {};
        for (UINT i = 0; i < 4; ++i) {
            ranges[i].RangeType = i == 0 ? D3D12_DESCRIPTOR_RANGE_TYPE_SRV :
                i == 3 ? D3D12_DESCRIPTOR_RANGE_TYPE_CBV : D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
            ranges[i].NumDescriptors = 1;
            ranges[i].BaseShaderRegister = i == 2 ? 1 : 0;
            args[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            args[i].DescriptorTable = {1, &ranges[i]};
        }
        args[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        args[4].Constants = {1, 0, 4};
        D3D12_ROOT_SIGNATURE_DESC sig = {};
        sig.NumParameters = 5;
        sig.pParameters = args;
        sig.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT |
                    D3D12_ROOT_SIGNATURE_FLAG_ALLOW_STREAM_OUTPUT;
        ComPtr<ID3DBlob> blob;
        check(D3D12SerializeRootSignature(&sig, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr), "root blob");
        check(dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                       IID_PPV_ARGS(&root)), "root signature");
    }

    void validate() {
        check(dev->GetDeviceRemovedReason(), "device lost");
        if (!info) return;
        for (UINT64 i = 0; i < info->GetNumStoredMessagesAllowedByRetrievalFilter(); ++i) {
            SIZE_T size = 0;
            check(info->GetMessage(i, nullptr, &size), "debug size");
            Bytes buf(size);
            auto *m = reinterpret_cast<D3D12_MESSAGE *>(buf.data());
            check(info->GetMessage(i, m, &size), "debug message");
            if (m->Severity <= D3D12_MESSAGE_SEVERITY_ERROR) throw std::runtime_error(m->pDescription);
        }
    }
};

static D3D12_RESOURCE_DESC bufferDesc(UINT n, Flags flags = D3D12_RESOURCE_FLAG_NONE)
{
    D3D12_RESOURCE_DESC d = {};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = n; d.Height = d.DepthOrArraySize = d.MipLevels = d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR; d.Flags = flags;
    return d;
}

static D3D12_RESOURCE_DESC texture(Format f, Flags flags = D3D12_RESOURCE_FLAG_NONE,
                                   UINT samples = 1, UINT mips = 1, UINT layers = 1)
{
    D3D12_RESOURCE_DESC d = bufferDesc(N, flags);
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Height = N; d.MipLevels = (UINT16)mips; d.DepthOrArraySize = (UINT16)layers;
    d.Format = f; d.SampleDesc.Count = samples; d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    return d;
}

static D3D12_TEXTURE_COPY_LOCATION location(Resource *r, UINT sub = 0)
{
    D3D12_TEXTURE_COPY_LOCATION loc = {};
    loc.pResource = r;
    loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    loc.SubresourceIndex = sub;
    return loc;
}

struct Frame {
    Gpu &g;
    ID3D12Device *dev;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> cmd;
    ComPtr<ID3D12DescriptorHeap> views, cpu, rtvs, dsvs;
    std::vector<ComPtr<IUnknown>> keep;
    UINT step;

    ComPtr<ID3D12DescriptorHeap> heap(D3D12_DESCRIPTOR_HEAP_TYPE type, bool visible) {
        D3D12_DESCRIPTOR_HEAP_DESC d = {};
        d.Type = type; d.NumDescriptors = 4;
        if (visible) d.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        ComPtr<ID3D12DescriptorHeap> h;
        check(dev->CreateDescriptorHeap(&d, IID_PPV_ARGS(&h)), "heap");
        return h;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE slot(UINT i) {
        auto h = views->GetCPUDescriptorHandleForHeapStart(); h.ptr += i * step; return h;
    }
    D3D12_GPU_DESCRIPTOR_HANDLE gpu(UINT i) {
        auto h = views->GetGPUDescriptorHandleForHeapStart(); h.ptr += i * step; return h;
    }
    explicit Frame(Gpu &ctx) : g(ctx), dev(g.dev.Get()) {
        if (g.info) g.info->ClearStoredMessages();
        check(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)), "allocator");
        check(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr,
                                     IID_PPV_ARGS(&cmd)), "list");
        views = heap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, true);
        step = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        ID3D12DescriptorHeap *bound = views.Get();
        cmd->SetDescriptorHeaps(1, &bound);
        cmd->SetComputeRootSignature(g.root.Get());
        cmd->SetGraphicsRootSignature(g.root.Get());
        D3D12_SHADER_RESOURCE_VIEW_DESC s = {};
        s.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        s.Format = DXGI_FORMAT_R32_UINT; s.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        s.Buffer.NumElements = 1;
        dev->CreateShaderResourceView(nullptr, &s, slot(0));
        D3D12_UNORDERED_ACCESS_VIEW_DESC u = {};
        u.Format = DXGI_FORMAT_R32_UINT; u.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        u.Buffer.NumElements = 1;
        for (UINT i : {1u, 2u}) dev->CreateUnorderedAccessView(nullptr, nullptr, &u, slot(i));
        dev->CreateConstantBufferView(nullptr, slot(3));
        for (UINT i = 0; i < 4; ++i) {
            cmd->SetGraphicsRootDescriptorTable(i, gpu(i));
            cmd->SetComputeRootDescriptorTable(i, gpu(i));
        }
        const UINT zero[4] = {};
        cmd->SetGraphicsRoot32BitConstants(4, 4, zero, 0);
        cmd->SetComputeRoot32BitConstants(4, 4, zero, 0);
    }

    Resource *make(const D3D12_RESOURCE_DESC &d, State state, D3D12_HEAP_TYPE type = D3D12_HEAP_TYPE_DEFAULT) {
        D3D12_HEAP_PROPERTIES props = {};
        props.Type = type; props.CreationNodeMask = props.VisibleNodeMask = 1;
        ComPtr<Resource> r;
        check(dev->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &d, state, nullptr,
                                           IID_PPV_ARGS(&r)), "resource");
        keep.emplace_back(r);
        return r.Get();
    }
    Resource *upload(const void *data, UINT bytes) {
        Resource *r = make(bufferDesc(bytes), D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_HEAP_TYPE_UPLOAD);
        void *ptr = nullptr;
        const D3D12_RANGE none = {};
        check(r->Map(0, &none, &ptr), "upload map");
        std::memcpy(ptr, data, bytes);
        r->Unmap(0, nullptr);
        return r;
    }
    void barrier(Resource *r, State from, State to) {
        if (from == to) return;
        D3D12_RESOURCE_BARRIER b = {};
        b.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
        cmd->ResourceBarrier(1, &b);
    }
    Resource *buffer(UINT bytes, State target, BYTE seed = 0) {
        auto *r = make(bufferDesc(bytes, target == unordered ? allowUA : D3D12_RESOURCE_FLAG_NONE), copyDst);
        cmd->CopyBufferRegion(r, 0, upload(Bytes(bytes, seed).data(), bytes), 0, bytes);
        barrier(r, copyDst, target);
        return r;
    }
    void submit() {
        check(cmd->Close(), "close");
        g.validate();
        ID3D12CommandList *lists[] = {cmd.Get()};
        g.queue->ExecuteCommandLists(1, lists);
        check(g.queue->Signal(g.fence.Get(), ++g.serial), "signal");
        if (g.fence->GetCompletedValue() < g.serial) {
            HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (!event) throw std::runtime_error("event");
            HRESULT hr = g.fence->SetEventOnCompletion(g.serial, event);
            DWORD result = SUCCEEDED(hr) ? WaitForSingleObject(event, 2500) : WAIT_FAILED;
            CloseHandle(event);
            check(hr, "completion");
            if (result != WAIT_OBJECT_0) throw std::runtime_error("fence timeout");
        }
        g.validate();
    }
    D3D12_TEXTURE_COPY_LOCATION footprint(Resource *r, UINT sub, UINT &rows, UINT64 &width, UINT64 &size) {
        D3D12_TEXTURE_COPY_LOCATION loc = {};
        loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        const auto d = r->GetDesc();
        dev->GetCopyableFootprints(&d, sub, 1, 0, &loc.PlacedFootprint, &rows, &width, &size);
        if (!size || size > 1024 * 1024 || !rows || !width ||
            width > loc.PlacedFootprint.Footprint.RowPitch ||
            UINT64(rows - 1) * loc.PlacedFootprint.Footprint.RowPitch + width > size)
            throw std::runtime_error("invalid copy footprint");
        return loc;
    }
    Bytes read(Resource *r, State from, UINT sub = 0) {
        barrier(r, from, copySrc);
        UINT rows = 1, pitch = 0;
        UINT64 n = r->GetDesc().Width, size = n;
        Resource *out;
        if (r->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
            out = make(bufferDesc((UINT)n), copyDst, D3D12_HEAP_TYPE_READBACK);
            cmd->CopyBufferRegion(out, 0, r, 0, n);
        } else {
            auto src = location(r, sub), dst = footprint(r, sub, rows, n, size);
            out = make(bufferDesc((UINT)size), copyDst, D3D12_HEAP_TYPE_READBACK);
            dst.pResource = out;
            pitch = dst.PlacedFootprint.Footprint.RowPitch;
            cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        }
        submit();
        void *p = nullptr;
        D3D12_RANGE range = {0, (SIZE_T)size}, none = {};
        check(out->Map(0, &range, &p), "readback");
        Bytes bytes(rows * n);
        for (UINT i = 0; i < rows; ++i)
            std::memcpy(bytes.data() + i * n, (BYTE *)p + i * pitch, (size_t)n);
        out->Unmap(0, &none);
        return bytes;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE target(Resource *r, Format fmt, UINT samples = 1) {
        rtvs = heap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, false);
        auto h = rtvs->GetCPUDescriptorHandleForHeapStart();
        D3D12_RENDER_TARGET_VIEW_DESC d = {};
        d.Format = fmt;
        d.ViewDimension = samples > 1 ? D3D12_RTV_DIMENSION_TEXTURE2DMS : D3D12_RTV_DIMENSION_TEXTURE2D;
        dev->CreateRenderTargetView(r, &d, h);
        return h;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE depth(Resource *r, Format fmt, UINT index = 0) {
        if (!dsvs) dsvs = heap(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, false);
        auto h = dsvs->GetCPUDescriptorHandleForHeapStart();
        h.ptr += index * dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
        D3D12_DEPTH_STENCIL_VIEW_DESC d = {};
        d.Format = fmt; d.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        if (index == 1) d.Flags = D3D12_DSV_FLAG_READ_ONLY_DEPTH;
        dev->CreateDepthStencilView(r, &d, h);
        return h;
    }
    void pipeline(D3D12_GRAPHICS_PIPELINE_STATE_DESC &d) {
        ComPtr<ID3D12PipelineState> p;
        check(dev->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&p)), "graphics PSO");
        keep.emplace_back(p);
        cmd->SetPipelineState(p.Get());
    }
    void compute(const string &src) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC d = {};
        d.pRootSignature = g.root.Get(); d.CS = shader(src, "cs_5_0");
        ComPtr<ID3D12PipelineState> p;
        check(dev->CreateComputePipelineState(&d, IID_PPV_ARGS(&p)), "compute PSO");
        keep.emplace_back(p);
        cmd->SetPipelineState(p.Get());
    }
    void indirect(bool dispatch, bool constants, UINT count) {
        D3D12_INDIRECT_ARGUMENT_DESC args[2] = {};
        UINT data[8] = {9, 27, 81, 243, dispatch ? 1u : 3u, 1, dispatch ? 1u : 0u, 0};
        args[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
        args[0].Constant = {4, 0, 4};
        args[1].Type = dispatch ? D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH : D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
        D3D12_COMMAND_SIGNATURE_DESC desc = {};
        desc.ByteStride = (dispatch ? 12u : 16u) + (constants ? 16u : 0u);
        desc.NumArgumentDescs = constants ? 2 : 1;
        desc.pArgumentDescs = args + (constants ? 0 : 1);
        ComPtr<ID3D12CommandSignature> sig;
        check(dev->CreateCommandSignature(&desc, constants ? g.root.Get() : nullptr,
                                         IID_PPV_ARGS(&sig)), "command signature");
        keep.emplace_back(sig);
        auto *argBuffer = upload(data + (constants ? 0 : 4), desc.ByteStride);
        cmd->ExecuteIndirect(sig.Get(), 1, argBuffer, 0, upload(&count, sizeof count), 0);
    }
};

static const char vs[] =
    "float4 main(uint i:SV_VertexID):SV_Position {"
    "return float4(i==1?3:-1,i==2?-3:1,0.5,1);}";
static const char solid[] = "float4 main():SV_Target{return float4(.75,.25,.5,.875);}";

static D3D12_GRAPHICS_PIPELINE_STATE_DESC graphics(Frame &f, Format fmt)
{
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d = {};
    d.pRootSignature = f.g.root.Get();
    d.VS = shader(vs, "vs_5_0");
    if (fmt != DXGI_FORMAT_UNKNOWN) {
        d.NumRenderTargets = 1; d.RTVFormats[0] = fmt;
        d.PS = shader(solid, "ps_5_0");
    }
    d.SampleDesc.Count = 1; d.SampleMask = UINT_MAX;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.RasterizerState.DepthClipEnable = TRUE;
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    auto &b = d.BlendState.RenderTarget[0];
    b.SrcBlend = b.SrcBlendAlpha = D3D12_BLEND_ONE;
    b.DestBlend = b.DestBlendAlpha = D3D12_BLEND_ZERO;
    b.BlendOp = b.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    b.LogicOp = D3D12_LOGIC_OP_NOOP;
    b.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    auto &ds = d.DepthStencilState;
    ds.DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
    ds.StencilReadMask = ds.StencilWriteMask = 0xff;
    ds.FrontFace = ds.BackFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
                                 D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS};
    return d;
}

static void raster(Frame &f, const string &which = "")
{
    D3D12_VIEWPORT v = {0, 0, (float)N, (float)N, 0, 1};
    D3D12_RECT r = {0, 0, N, N};
    if (which == "empty viewport") v.Width = 0;
    if (which == "outside viewport") v.TopLeftX = 40;
    if (which == "empty scissor") r.left = r.right = 5;
    if (which == "outside scissor") r.top = 20, r.bottom = 40;
    f.cmd->RSSetViewports(1, &v);
    f.cmd->RSSetScissorRects(1, &r);
    f.cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
}

static void outputView(Frame &f, Resource *r, UINT slot, UINT words)
{
    D3D12_UNORDERED_ACCESS_VIEW_DESC v = {};
    v.Format = DXGI_FORMAT_R32_TYPELESS; v.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    v.Buffer.NumElements = words; v.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    f.dev->CreateUnorderedAccessView(r, nullptr, &v, f.slot(slot));
}

static Bytes buffers(Frame &f, const string &which)
{
    const bool nullView = which.find("null") == 0;
    const bool write = which.find("UAV") != string::npos;
    const bool raw = which.find("raw") != string::npos;
    const bool structured = which.find("structured") != string::npos;
    const bool indirect = which.find("indirect") == 0;
    auto *out = f.buffer(32, unordered, 0xcd);
    outputView(f, out, 2, 8);
    string declarations = "RWByteAddressBuffer dst:register(u1);";
    string body;
    Resource *source = nullptr;
    if (indirect) {
        declarations += "cbuffer Args:register(b1){uint4 c;}";
        body = "dst.Store4(0,c+1);";
    } else if (which == "null CBV") {
        declarations += "cbuffer Zero:register(b0){uint4 q;}";
        body = "dst.Store4(0,q+uint4(1,2,3,4));";
    } else {
        // Four words at a nonzero offset in a larger allocation. Guards on
        // both sides also catch an out-of-view store that escaped its view.
        const UINT init[12] = {11,12,13,14,21,22,23,24,31,32,33,34};
        if (!nullView) {
            source = f.make(bufferDesc(sizeof init, write ? allowUA : D3D12_RESOURCE_FLAG_NONE), copyDst);
            f.cmd->CopyBufferRegion(source, 0, f.upload(init, sizeof init), 0, sizeof init);
            f.barrier(source, copyDst, write ? unordered : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        Format fmt = raw ? DXGI_FORMAT_R32_TYPELESS : structured ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R32_UINT;
        UINT stride = structured ? 4u : 0u;
        if (write) {
            D3D12_UNORDERED_ACCESS_VIEW_DESC u = {};
            u.ViewDimension = D3D12_UAV_DIMENSION_BUFFER; u.Format = fmt;
            u.Buffer.NumElements = 4; u.Buffer.FirstElement = nullView ? 0u : 4u;
            u.Buffer.StructureByteStride = stride;
            if (raw) u.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
            f.dev->CreateUnorderedAccessView(source, nullptr, &u, f.slot(1));
            declarations += "RW";
        } else {
            D3D12_SHADER_RESOURCE_VIEW_DESC v = {};
            v.ViewDimension = D3D12_SRV_DIMENSION_BUFFER; v.Format = fmt;
            v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            v.Buffer.NumElements = 4; v.Buffer.FirstElement = nullView ? 0u : 4u;
            v.Buffer.StructureByteStride = stride;
            if (raw) v.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
            f.dev->CreateShaderResourceView(source, &v, f.slot(0));
        }
        declarations += raw ? "ByteAddressBuffer" : structured ? "StructuredBuffer<uint>" : "Buffer<uint>";
        declarations += write ? " x:register(u0);" : " x:register(t0);";
        body = raw ? "uint v=x.Load(i*4);" : "uint v=x[i];";
        body += "dst.Store(i*4,v+0x100u+i);";
        if (write) body += raw ? "x.Store(i*4,v+9u);" : "x[i]=v+9u;";
    }
    f.compute(declarations + "[numthreads(" + (indirect || which == "null CBV" ? "1" : "8") +
              ",1,1)] void main(uint i:SV_DispatchThreadID){" + body + "}");
    if (indirect) f.indirect(true, which != "indirect dispatch count 0", which == "indirect dispatch count 0" ? 0 : 1);
    else f.cmd->Dispatch(1, 1, 1);
    if (!write || !source) return f.read(out, unordered);
    auto *combined = f.make(bufferDesc(80), copyDst);
    f.barrier(out, unordered, copySrc);
    f.barrier(source, unordered, copySrc);
    f.cmd->CopyBufferRegion(combined, 0, out, 0, 32);
    f.cmd->CopyBufferRegion(combined, 32, source, 0, 48);
    return f.read(combined, copyDst);
}

static Bytes draw(Frame &f, const string &which, UINT mask)
{
    const bool srgb = which == "sRGB typeless RTV";
    const bool dual = which == "dual source blend";
    const bool alpha = which == "A8 alpha blend";
    Format fmt = rgba;
    if (srgb) fmt = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    if (which == "A8_UNORM" || alpha) fmt = DXGI_FORMAT_A8_UNORM;
    if (which == "UINT target") fmt = DXGI_FORMAT_R8G8B8A8_UINT;
    if (which == "SINT target") fmt = DXGI_FORMAT_R8G8B8A8_SINT;
    if (which == "R11G11B10") fmt = DXGI_FORMAT_R11G11B10_FLOAT;
    auto *rt = f.make(texture(srgb ? DXGI_FORMAT_R8G8B8A8_TYPELESS : fmt, allowRT), render);
    auto view = f.target(rt, fmt);
    const float clear[] = {.125f,.5f,.75f,.375f}, zero[4] = {};
    f.cmd->ClearRenderTargetView(view, which.find("INT target") != string::npos ? zero : clear, 0, nullptr);
    auto d = graphics(f, fmt);
    auto &b = d.BlendState.RenderTarget[0];
    b.RenderTargetWriteMask = (UINT8)mask;
    raster(f, which);
    if (which == "UINT target") d.PS = shader("uint4 main():SV_Target{return uint4(1,17,129,248);}", "ps_5_0");
    if (which == "SINT target") d.PS = shader("int4 main():SV_Target{return int4(-99,11,-7,96);}", "ps_5_0");
    if (which == "indirect draw constants")
        d.PS = shader("cbuffer C:register(b1){uint4 c;}float4 main():SV_Target{return float4(c)/255.0;}", "ps_5_0");
    if (which.find("blend") != string::npos) {
        b.BlendEnable = TRUE;
        b.SrcBlend = D3D12_BLEND_SRC_ALPHA; b.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
        b.SrcBlendAlpha = D3D12_BLEND_SRC_ALPHA; b.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
        if (which == "constant blend") {
            const float k[] = {.125f,.375f,.625f,.75f};
            f.cmd->OMSetBlendFactor(k);
            b.SrcBlend = b.SrcBlendAlpha = D3D12_BLEND_BLEND_FACTOR;
            b.DestBlend = b.DestBlendAlpha = D3D12_BLEND_INV_BLEND_FACTOR;
        } else if (dual) {
            d.PS = shader("void main(out float4 a:SV_Target0,out float4 b:SV_Target1){"
                          "a=float4(1,.125,.5,.25);b=float4(.25,.5,.75,.875);}", "ps_5_0");
            b.SrcBlend = D3D12_BLEND_SRC1_COLOR; b.DestBlend = D3D12_BLEND_INV_SRC1_COLOR;
            b.SrcBlendAlpha = D3D12_BLEND_SRC1_ALPHA; b.DestBlendAlpha = D3D12_BLEND_INV_SRC1_ALPHA;
        } else if (which == "destination blend") {
            b.SrcBlend = D3D12_BLEND_DEST_COLOR; b.DestBlend = D3D12_BLEND_INV_DEST_COLOR;
            b.SrcBlendAlpha = D3D12_BLEND_DEST_ALPHA; b.DestBlendAlpha = D3D12_BLEND_INV_DEST_ALPHA;
        }
    }
    D3D12_CPU_DESCRIPTOR_HANDLE ds = {};
    if (which == "depth bias" || which == "read only depth" || which == "stencil reference") {
        bool stencil = which == "stencil reference", sample = which == "read only depth";
        d.DSVFormat = stencil ? DXGI_FORMAT_D24_UNORM_S8_UINT : DXGI_FORMAT_D32_FLOAT;
        auto *z = f.make(texture(sample ? DXGI_FORMAT_R32_TYPELESS : d.DSVFormat, allowDS), depthWrite);
        ds = f.depth(z, d.DSVFormat);
        auto flags = stencil ? D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL : D3D12_CLEAR_FLAG_DEPTH;
        f.cmd->ClearDepthStencilView(ds, flags, sample ? .625f : .5f, 0x95, 0, nullptr);
        auto &s = d.DepthStencilState;
        s.DepthEnable = !stencil;
        if (stencil) {
            s.StencilEnable = TRUE;
            s.StencilReadMask = 0xf;
            s.FrontFace.StencilFunc = s.BackFace.StencilFunc = D3D12_COMPARISON_FUNC_EQUAL;
            f.cmd->OMSetStencilRef(5);
        } else if (sample) {
            f.barrier(z, depthWrite, D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            ds = f.depth(z, d.DSVFormat, 1);
            D3D12_SHADER_RESOURCE_VIEW_DESC v = {};
            v.Format = DXGI_FORMAT_R32_FLOAT; v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; v.Texture2D.MipLevels = 1;
            f.dev->CreateShaderResourceView(z, &v, f.slot(0));
            d.PS = shader("Texture2D<float> z:register(t0);float4 main(float4 p:SV_Position):SV_Target{"
                          "return float4(z.Load(int3(p.xy,0)),.5,.125,1);}", "ps_5_0");
        } else {
            d.RasterizerState.DepthBias = -8;
            s.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
        }
    }
    if (which == "depth clip disabled") {
        d.RasterizerState.DepthClipEnable = FALSE;
        d.VS = shader("float4 main(uint i:SV_VertexID):SV_Position{"
                      "return float4(i==1?3:-1,i==2?-3:1,1.25,1);}", "vs_5_0");
    }
    D3D12_INPUT_ELEMENT_DESC elem = {"DATA", 0, DXGI_FORMAT_R32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0};
    if (which == "missing vertex buffer" || which == "short vertex buffer") {
        d.InputLayout = {&elem, 1};
        const string io = "struct V{float4 pos:SV_Position;float value:TEXCOORD0;};";
        d.VS = shader(io + "V main(float x:DATA,uint i:SV_VertexID){V o;"
                      "o.pos=float4(i==1?3:-1,i==2?-3:1,.5,1);o.value=x;return o;}", "vs_5_0");
        d.PS = shader(io + "float4 main(V v):SV_Target{return float4(v.value,.25,1,1);}", "ps_5_0");
        D3D12_VERTEX_BUFFER_VIEW vb = {};
        if (which == "short vertex buffer") {
            const float values[] = {.25f,.75f,1};
            vb = {f.upload(values, sizeof values)->GetGPUVirtualAddress(), 8, 4};
        }
        f.cmd->IASetVertexBuffers(0, 1, &vb);
    }
    bool strip = which.find("strip cut") == 0;
    if (strip) {
        const bool wide = which == "strip cut 32";
        const UINT16 a[] = {0,1,2,0xffff,3,4,5};
        const UINT32 b32[] = {0,1,2,0xffffffffu,3,4,5};
        Resource *r = wide ? f.upload(b32, sizeof b32) : f.upload(a, sizeof a);
        D3D12_INDEX_BUFFER_VIEW ib = {r->GetGPUVirtualAddress(), (UINT)r->GetDesc().Width,
                                      wide ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT};
        d.IBStripCutValue = wide ? D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFFFFFF : D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFF;
        d.VS = shader("float4 main(uint i:SV_VertexID):SV_Position{"
                      "float x=i>=3?.1875:-.9375;return float4(x+(i%3==1?.75:0),i%3==2?-.8125:.9375,.5,1);}", "vs_5_0");
        f.cmd->IASetIndexBuffer(&ib);
        f.cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    }
    f.pipeline(d);
    f.cmd->OMSetRenderTargets(1, &view, FALSE, ds.ptr ? &ds : nullptr);
    if (strip) f.cmd->DrawIndexedInstanced(7, 1, 0, 0, 0);
    else if (which == "indirect draw count 0") f.indirect(false, false, 0);
    else if (which == "indirect draw constants") f.indirect(false, true, 1);
    else f.cmd->DrawInstanced(3, 1, 0, 0);
    return f.read(rt, render);
}

static Bytes noTarget(Frame &f, bool nullPS)
{
    auto d = graphics(f, DXGI_FORMAT_UNKNOWN);
    raster(f);
    Resource *result;
    if (nullPS) {
        d.DSVFormat = DXGI_FORMAT_D32_FLOAT;
        d.DepthStencilState.DepthEnable = TRUE;
        d.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        result = f.make(texture(d.DSVFormat, allowDS), depthWrite);
        auto ds = f.depth(result, d.DSVFormat);
        f.cmd->ClearDepthStencilView(ds, D3D12_CLEAR_FLAG_DEPTH, 1, 0, 0, nullptr);
        f.cmd->OMSetRenderTargets(0, nullptr, FALSE, &ds);
    } else {
        result = f.buffer(N*N*4, unordered, 0xcd);
        outputView(f, result, 1, N*N);
        d.PS = shader("RWByteAddressBuffer pixels:register(u0);"
                      "void main(float4 p:SV_Position){uint i=(uint)p.x+16*(uint)p.y;pixels.Store(4*i,i+17);}", "ps_5_0");
        f.cmd->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
    }
    f.pipeline(d);
    f.cmd->DrawInstanced(3, 1, 0, 0);
    return f.read(result, nullPS ? depthWrite : unordered);
}

static Bytes stream(Frame &f, bool lines)
{
    auto d = graphics(f, DXGI_FORMAT_UNKNOWN);
    d.PrimitiveTopologyType = lines ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE : D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
    d.VS = shader("void main(uint i:SV_VertexID,out float4 p:SV_Position,out float4 v:DATA){"
                  "p=float4(i*.25-.5,0,.5,1);v=float4(2*i,1+i,7-i,1);}", "vs_5_0");
    D3D12_SO_DECLARATION_ENTRY decl = {0, "DATA", 0, 0, 4, 0};
    UINT stride = 16;
    d.StreamOutput = {&decl, 1, &stride, 1, D3D12_SO_NO_RASTERIZED_STREAM};
    f.pipeline(d);
    const State state = D3D12_RESOURCE_STATE_STREAM_OUT;
    auto *data = f.buffer(128, state, 0x7e), *count = f.buffer(8, state);
    D3D12_STREAM_OUTPUT_BUFFER_VIEW so = {data->GetGPUVirtualAddress(), 128, count->GetGPUVirtualAddress()};
    f.cmd->SOSetTargets(0, 1, &so);
    f.cmd->IASetPrimitiveTopology(lines ? D3D_PRIMITIVE_TOPOLOGY_LINELIST : D3D_PRIMITIVE_TOPOLOGY_POINTLIST);
    f.cmd->DrawInstanced(6, 1, 0, 0);
    f.barrier(data, state, copySrc);
    f.barrier(count, state, copySrc);
    auto *out = f.make(bufferDesc(132), copyDst);
    f.cmd->CopyBufferRegion(out, 0, data, 0, 128);
    f.cmd->CopyBufferRegion(out, 128, count, 0, 4);
    return f.read(out, copyDst);
}

static Bytes copyTex(Frame &f, Format fmt, UINT sub)
{
    const auto desc = texture(fmt, D3D12_RESOURCE_FLAG_NONE, 1, 3, 2);
    auto *src = f.make(desc, copyDst), *dst = f.make(desc, copyDst);
    UINT rows;
    UINT64 width, bytes;
    auto up = f.footprint(src, sub, rows, width, bytes);
    Bytes data(bytes, 0x39);
    for (UINT i = 0; i < rows; ++i)
        for (UINT j = 0; j < width; ++j)
            data[i * up.PlacedFootprint.Footprint.RowPitch + j] = (BYTE)(17 + i*31 + 7*j);
    up.pResource = f.upload(data.data(), (UINT)bytes);
    auto a = location(src, sub), b = location(dst, sub);
    f.cmd->CopyTextureRegion(&a, 0, 0, 0, &up, nullptr);
    f.barrier(src, copyDst, copySrc);
    f.cmd->CopyTextureRegion(&b, 0, 0, 0, &a, nullptr);
    return f.read(dst, copyDst, sub);
}

// Read through a typed SRV to exclude the undefined X bits of a depth plane.
static Bytes copyPlane(Frame &f, bool stencil)
{
    const auto d = texture(DXGI_FORMAT_R24G8_TYPELESS, allowDS);
    auto *src = f.make(d, depthWrite), *dst = f.make(d, depthWrite);
    auto a = f.depth(src, DXGI_FORMAT_D24_UNORM_S8_UINT);
    auto b = f.depth(dst, DXGI_FORMAT_D24_UNORM_S8_UINT, 2);
    auto flags = D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL;
    f.cmd->ClearDepthStencilView(a, flags, .625f, 0x6b, 0, nullptr);
    f.cmd->ClearDepthStencilView(b, flags, .25f, 0x33, 0, nullptr);
    f.barrier(src, depthWrite, copySrc);
    f.barrier(dst, depthWrite, copyDst);
    const UINT plane = stencil ? 1 : 0;
    auto from = location(src, plane), to = location(dst, plane);
    f.cmd->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    f.barrier(dst, copyDst, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    D3D12_SHADER_RESOURCE_VIEW_DESC s = {};
    s.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    s.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; s.Texture2D.MipLevels = 1;
    s.Texture2D.PlaneSlice = plane;
    s.Format = stencil ? DXGI_FORMAT_X24_TYPELESS_G8_UINT : DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    f.dev->CreateShaderResourceView(dst, &s, f.slot(0));
    auto *rt = f.make(texture(rgba, allowRT), render);
    auto view = f.target(rt, rgba);
    auto p = graphics(f, rgba);
    p.PS = shader(stencil ?
        "Texture2D<uint2> t:register(t0);float4 main(float4 p:SV_Position):SV_Target{return t.Load(int3(p.xy,0)).y/255.;}" :
        "Texture2D<float> t:register(t0);float4 main(float4 p:SV_Position):SV_Target{return t.Load(int3(p.xy,0));}", "ps_5_0");
    f.pipeline(p);
    raster(f);
    f.cmd->OMSetRenderTargets(1, &view, FALSE, nullptr);
    f.cmd->DrawInstanced(3, 1, 0, 0);
    return f.read(rt, render);
}

static Bytes resolve(Frame &f)
{
    auto *src = f.make(texture(rgba, allowRT, 4), render);
    auto *dst = f.make(texture(rgba), D3D12_RESOURCE_STATE_RESOLVE_DEST);
    auto v = f.target(src, rgba, 4);
    const float grey[] = {.25f,.375f,.75f,1};
    f.cmd->ClearRenderTargetView(v, grey, 0, nullptr);
    auto d = graphics(f, rgba);
    d.SampleDesc.Count = 4;
    d.SampleMask = 5; // two covered samples
    d.RasterizerState.MultisampleEnable = TRUE;
    f.pipeline(d);
    raster(f);
    f.cmd->OMSetRenderTargets(1, &v, FALSE, nullptr);
    f.cmd->DrawInstanced(3, 1, 0, 0);
    f.barrier(src, render, D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
    f.cmd->ResolveSubresource(dst, 0, src, 0, rgba);
    return f.read(dst, D3D12_RESOURCE_STATE_RESOLVE_DEST);
}

static Bytes clearUav(Frame &f, bool fp, bool rects)
{
    Format fmt = fp ? DXGI_FORMAT_R32_FLOAT : DXGI_FORMAT_R32_UINT;
    auto *r = f.make(texture(fmt, allowUA), unordered);
    f.cpu = f.heap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, false);
    auto cpu = f.cpu->GetCPUDescriptorHandleForHeapStart();
    D3D12_UNORDERED_ACCESS_VIEW_DESC d = {};
    d.Format = fmt; d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    f.dev->CreateUnorderedAccessView(r, nullptr, &d, cpu);
    f.dev->CopyDescriptorsSimple(1, f.slot(1), cpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_RECT boxes[] = {{1,2,6,9}, {9,4,16,16}};
    for (int i = 0; i <= (rects ? 1 : 0); ++i) {
        if (i) {
            D3D12_RESOURCE_BARRIER u = {};
            u.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; u.UAV.pResource = r;
            f.cmd->ResourceBarrier(1, &u);
        }
        const UINT ui[] = {i ? 0x12345678u : 0x7e197501u,0,0,0};
        const float fl[] = {i ? -.375f : 1.5f,0,0,0};
        if (fp) f.cmd->ClearUnorderedAccessViewFloat(f.gpu(1), cpu, r, fl, i ? 2 : 0, i ? boxes : nullptr);
        else f.cmd->ClearUnorderedAccessViewUint(f.gpu(1), cpu, r, ui, i ? 2 : 0, i ? boxes : nullptr);
    }
    return f.read(r, unordered);
}

static Bytes aliases(Frame &f)
{
    D3D12_HEAP_DESC hd = {};
    hd.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    hd.Properties.CreationNodeMask = hd.Properties.VisibleNodeMask = 1;
    hd.SizeInBytes = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
    ComPtr<ID3D12Heap> h;
    check(f.dev->CreateHeap(&hd, IID_PPV_ARGS(&h)), "placed heap");
    const auto d = bufferDesc(256);
    ComPtr<Resource> r[2];
    auto *out = f.make(bufferDesc(512), copyDst);
    for (int i = 0; i < 2; ++i) {
        check(f.dev->CreatePlacedResource(h.Get(), 0, &d, copyDst, nullptr, IID_PPV_ARGS(&r[i])), "placed buffer");
        D3D12_RESOURCE_BARRIER a = {};
        a.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
        a.Aliasing = {i ? r[0].Get() : nullptr, r[i].Get()};
        f.cmd->ResourceBarrier(1, &a);
        // Fully initialize each resource after activation; no data inheritance.
        auto *src = f.upload(Bytes(256, i ? 0xb7 : 0x39).data(), 256);
        f.cmd->CopyBufferRegion(r[i].Get(), 0, src, 0, 256);
        f.barrier(r[i].Get(), copyDst, copySrc);
        f.cmd->CopyBufferRegion(out, 256*i, r[i].Get(), 0, 256);
    }
    return f.read(out, copyDst);
}

#include <functional>
struct Case { string name; int tolerance; std::function<Bytes(Frame &)> run; };
static std::vector<Case> cases()
{
    std::vector<Case> v;
    for (string s : {"null CBV", "null raw SRV", "null structured SRV", "null typed SRV",
                     "null raw UAV", "null structured UAV", "null typed UAV",
                     "raw SRV bounds", "structured SRV bounds", "typed SRV bounds",
                     "raw UAV bounds", "structured UAV bounds", "typed UAV bounds",
                     "indirect dispatch count 0", "indirect dispatch constants"})
        v.push_back({s, 0, [s](Frame &f){ return buffers(f, s); }});
    for (string s : {"A8_UNORM", "sRGB typeless RTV", "UINT target", "SINT target", "R11G11B10",
                     "constant blend", "dual source blend", "source alpha blend", "destination blend",
                     "A8 alpha blend", "depth bias", "read only depth", "stencil reference",
                     "depth clip disabled", "missing vertex buffer", "short vertex buffer",
                     "strip cut 16", "strip cut 32", "empty viewport", "outside viewport",
                     "empty scissor", "outside scissor", "indirect draw count 0", "indirect draw constants"}) {
        int tolerance = s == "sRGB typeless RTV" ? 2 : (s.find("INT target") != string::npos || s == "R11G11B10") ? 0 : 1;
        v.push_back({s, tolerance, [s](Frame &f){ return draw(f, s, 15); }});
    }
    for (UINT i = 0; i < 16; ++i)
        v.push_back({"RT write mask " + std::to_string(i), 1, [i](Frame &f){ return draw(f, "", i); }});
    v.push_back({"UAV draw without RTV", 0, [](Frame &f){ return noTarget(f, false); }});
    v.push_back({"null PS depth only", 0, [](Frame &f){ return noTarget(f, true); }});
    v.push_back({"SO points", 0, [](Frame &f){ return stream(f, false); }});
    v.push_back({"SO lines", 0, [](Frame &f){ return stream(f, true); }});
    v.push_back({"copy mip 2", 0, [](Frame &f){ return copyTex(f, rgba, 2); }});
    v.push_back({"copy layer 1 mip 1", 0, [](Frame &f){ return copyTex(f, rgba, 4); }});
    v.push_back({"copy depth plane", 1, [](Frame &f){ return copyPlane(f, false); }});
    v.push_back({"copy stencil plane", 0, [](Frame &f){ return copyPlane(f, true); }});
    v.push_back({"copy BC1", 0, [](Frame &f){ return copyTex(f, DXGI_FORMAT_BC1_UNORM, 3); }});
    v.push_back({"copy BC3", 0, [](Frame &f){ return copyTex(f, DXGI_FORMAT_BC3_UNORM, 4); }});
    v.push_back({"copy BC5", 0, [](Frame &f){ return copyTex(f, DXGI_FORMAT_BC5_UNORM, 5); }});
    v.push_back({"copy BC7", 0, [](Frame &f){ return copyTex(f, DXGI_FORMAT_BC7_UNORM, 1); }});
    v.push_back({"resolve 4x MSAA", 1, resolve});
    v.push_back({"clear UAV uint", 0, [](Frame &f){ return clearUav(f, false, false); }});
    v.push_back({"clear UAV float", 0, [](Frame &f){ return clearUav(f, true, false); }});
    v.push_back({"clear UAV uint rects", 0, [](Frame &f){ return clearUav(f, false, true); }});
    v.push_back({"clear UAV float rects", 0, [](Frame &f){ return clearUav(f, true, true); }});
    v.push_back({"alias placed buffers", 0, aliases});
    return v;
}

// Keep successful cases in one process for speed. If a device is lost, a
// call hangs or the UMD crashes, the parent starts fresh at the next case.
struct Reports {
    volatile LONG done;
    char lines[128][512];
};
static void report(Reports *r, LONG i, const Case &c, const char *status, string detail = {})
{
    for (char &ch : detail) if (ch == '\n' || ch == '\r') ch = ' ';
    std::snprintf(r->lines[i], sizeof r->lines[i], "%-4s %-30s%s%s", status, c.name.c_str(),
                  detail.empty() ? "" : " ", detail.c_str());
    InterlockedExchange(&r->done, i + 1);
}
static void worker(Reports *r, const std::vector<Case> &v, bool warp, bool debug)
{
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    std::unique_ptr<Gpu> a, b;
    try {
        if (debug) {
            ComPtr<ID3D12Debug> layer;
            check(D3D12GetDebugInterface(IID_PPV_ARGS(&layer)), "debug layer");
            layer->EnableDebugLayer();
        }
        a.reset(new Gpu(warp));
        b.reset(new Gpu(true));
    } catch (const std::exception &e) {
        for (LONG i = r->done; i < (LONG)v.size(); ++i) report(r, i, v[i], "FAIL", e.what());
        return;
    }
    for (LONG i = r->done; i < (LONG)v.size(); ++i) {
        const Case &c = v[i];
        const char *side = "WARP";
        try {
            auto run = [&](Gpu &g) {
                Frame f(g);
                auto bytes = c.run(f);
                if (bytes.empty()) throw std::runtime_error("empty readback");
                return bytes;
            };
            auto want = run(*b);
            side = warp ? "WARP2" : "GPU";
            auto got = run(*a);
            if (want.size() != got.size()) throw std::runtime_error("readback size mismatch");
            size_t bad = 0, first = 0;
            int most = 0;
            for (size_t j = 0; j < want.size(); ++j) {
                int delta = std::abs(int(want[j]) - int(got[j]));
                if (delta > c.tolerance && !bad++) first = j;
                most = std::max(most, delta);
            }
            char text[200] = {};
            if (bad) std::snprintf(text, sizeof text, "%zu of %zu differ, max %d, first byte %zu: %u vs %u, tolerance %d",
                    bad, got.size(), most, first, got[first], want[first], c.tolerance);
            report(r, i, c, bad ? "diff" : "ok", text);
        } catch (const std::exception &e) {
            report(r, i, c, "FAIL", string(side) + " " + e.what());
            // Do not reuse an unhealthy device or wait on its teardown.
            ExitProcess(3);
        }
    }
}

int main(int argc, char **argv)
{
    auto all = cases();
    bool warp = false, debug = false;
    HANDLE shared = nullptr;
    string name;
    for (int i = 1; i < argc; ++i) {
        string arg = argv[i];
        if (arg == "--warp" || arg == "--warp-only") warp = true;
        else if (arg == "--debug") debug = true;
        else if (arg == "--worker" && i+1 < argc) shared = (HANDLE)(uintptr_t)std::strtoull(argv[++i], nullptr, 10);
        else name = arg;
    }
    if (!name.empty()) all.erase(std::remove_if(all.begin(), all.end(),
        [&](const Case &c){return c.name != name;}), all.end());
    if (all.empty() || all.size() > 128) return 2;
    if (shared) {
        auto *r = (Reports *)MapViewOfFile(shared, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Reports));
        if (!r || r->done < 0 || r->done >= (LONG)all.size()) return 2;
        worker(r, all, warp, debug);
        return 0;
    }
    SECURITY_ATTRIBUTES sa = {sizeof(sa), nullptr, TRUE};
    shared = CreateFileMappingW(INVALID_HANDLE_VALUE, &sa, PAGE_READWRITE, 0, sizeof(Reports), nullptr);
    auto *r = (Reports *)MapViewOfFile(shared, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Reports));
    if (!r) return 2;
    WCHAR exe[32768];
    if (!GetModuleFileNameW(nullptr, exe, 32768)) return 2;
    std::wstring command = std::wstring(L"\"") + exe + L"\" --worker " + std::to_wstring((uintptr_t)shared);
    if (warp) command += L" --warp";
    if (debug) command += L" --debug";
    if (!name.empty()) command += L" \"" + std::wstring(name.begin(), name.end()) + L"\"";
    const ULONGLONG start = GetTickCount64();
    const LONG total = (LONG)all.size();
    LONG emitted = 0, failures = 0;
    while (emitted < total) {
        STARTUPINFOW si = {}; si.cb = sizeof si;
        PROCESS_INFORMATION pi = {};
        auto cmd = command;
        DWORD code = 0;
        const bool expired = GetTickCount64() - start > 55000;
        if (expired || !CreateProcessW(exe, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                                       nullptr, nullptr, &si, &pi)) {
            report(r, emitted, all[emitted], "FAIL", expired ? "suite timeout" : "CreateProcess");
        } else {
            LONG last = emitted;
            ULONGLONG tick = GetTickCount64();
            while (WaitForSingleObject(pi.hProcess, 25) == WAIT_TIMEOUT) {
                LONG done = InterlockedCompareExchange(&r->done, 0, 0);
                if (done != last) { last = done; tick = GetTickCount64(); }
                if (GetTickCount64() - tick > 5500 || GetTickCount64() - start > 55000) {
                    TerminateProcess(pi.hProcess, 98);
                    WaitForSingleObject(pi.hProcess, 1000);
                    break;
                }
            }
            GetExitCodeProcess(pi.hProcess, &code);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            LONG next = InterlockedCompareExchange(&r->done, 0, 0);
            if (next < total && (code != 3 || next == emitted)) {
                char error[96];
                std::snprintf(error, sizeof error, "worker exit 0x%08lx", (unsigned long)code);
                report(r, next, all[next], "FAIL", code == 98 ? "timeout" : error);
            }
        }
        while (emitted < r->done) {
            const char *line = r->lines[emitted++];
            std::puts(line);
            if (std::strncmp(line, "ok  ", 4)) ++failures;
        }
    }
    UnmapViewOfFile(r);
    CloseHandle(shared);
    std::printf("%s edges: %ld of %ld cases failed\n", failures ? "FAIL" : "PASS", failures, total);
    return failures ? 1 : 0;
}
