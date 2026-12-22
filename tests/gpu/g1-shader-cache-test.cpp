// SPDX-License-Identifier: MIT
// g1-shader-cache-test.cpp - #59 Full-Stack Persistent Shader & PSO Disk Cache Verification
// Tests:
//   1. D3D12_FEATURE_SHADER_CACHE capability reporting
//   2. ID3D12PipelineState::GetCachedBlob + CachedPSO round-trip (Graphics & Compute)
//   3. ID3D12Device1::CreatePipelineLibrary -> StorePipeline -> Serialize -> Reload -> LoadGraphics/ComputePipeline + Corruption/Version rejection
//   4. ID3D12Device9::ShaderCacheControl (DISABLE / ENABLE / CLEAR)
//   5. Cross-Process Cold vs Warm Disk Cache Benchmark across D3D12 (Gfx+CS), D3D11, and OpenGL 4.0

#ifndef UNICODE
#define UNICODE
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d12.h>
#include <d3d11.h>
#include <dxgi1_4.h>
#include <d3dcompiler.h>
#include <GL/gl.h>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <string>
#include <vector>

#ifndef D3D12_FEATURE_SHADER_CACHE
#define D3D12_FEATURE_SHADER_CACHE ((D3D12_FEATURE)19)
#endif

typedef struct SunxiPvrD12CacheStatsData {
    uint64_t usc_hits;
    uint64_t usc_misses;
    uint64_t usc_disk_hits;
    uint64_t nir_hits;
    uint64_t nir_misses;
    uint64_t nir_disk_hits;
} SunxiPvrD12CacheStatsData;
typedef void (__stdcall *PFN_SunxiPvrD12CacheStats)(SunxiPvrD12CacheStatsData *out_stats);
typedef void (__stdcall *PFN_SunxiPvrD12CacheControl)(uint32_t flags);

// Minimal OpenGL 2.0+ function pointers loaded via wglGetProcAddress
typedef unsigned int GLuint;
typedef int GLint;
typedef int GLsizei;
typedef char GLchar;
typedef unsigned int GLenum;
typedef ptrdiff_t GLsizeiptr;
#ifndef GL_VERTEX_SHADER
#define GL_VERTEX_SHADER   0x8B31
#define GL_FRAGMENT_SHADER 0x8B30
#define GL_COMPILE_STATUS  0x8B81
#define GL_LINK_STATUS     0x8B82
#define GL_FRAMEBUFFER     0x8D40
#define GL_COLOR_ATTACHMENT0 0x8CE0
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5
#define GL_ARRAY_BUFFER    0x8892
#define GL_STATIC_DRAW     0x88E4
#endif
typedef GLuint (APIENTRY *PFN_glCreateShader)(GLenum);
typedef void   (APIENTRY *PFN_glShaderSource)(GLuint, GLsizei, const GLchar **, const GLint *);
typedef void   (APIENTRY *PFN_glCompileShader)(GLuint);
typedef void   (APIENTRY *PFN_glGetShaderiv)(GLuint, GLenum, GLint *);
typedef GLuint (APIENTRY *PFN_glCreateProgram)(void);
typedef void   (APIENTRY *PFN_glAttachShader)(GLuint, GLuint);
typedef void   (APIENTRY *PFN_glLinkProgram)(GLuint);
typedef void   (APIENTRY *PFN_glGetProgramiv)(GLuint, GLenum, GLint *);
typedef void   (APIENTRY *PFN_glUseProgram)(GLuint);
typedef void   (APIENTRY *PFN_glDeleteShader)(GLuint);
typedef void   (APIENTRY *PFN_glDeleteProgram)(GLuint);
typedef void   (APIENTRY *PFN_glGenFramebuffers)(GLsizei, GLuint *);
typedef void   (APIENTRY *PFN_glBindFramebuffer)(GLenum, GLuint);
typedef void   (APIENTRY *PFN_glFramebufferTexture2D)(GLenum, GLenum, GLenum, GLuint, GLint);
typedef GLenum (APIENTRY *PFN_glCheckFramebufferStatus)(GLenum);
typedef void   (APIENTRY *PFN_glDeleteFramebuffers)(GLsizei, const GLuint *);
typedef void   (APIENTRY *PFN_glGenVertexArrays)(GLsizei, GLuint *);
typedef void   (APIENTRY *PFN_glBindVertexArray)(GLuint);
typedef void   (APIENTRY *PFN_glDeleteVertexArrays)(GLsizei, const GLuint *);

static int g_pass = 0, g_fail = 0;

static void Check(bool cond, const char *name, const char *detail = nullptr) {
    if (cond) {
        g_pass++;
        printf("PASS: %s%s%s\n", name, detail ? " — " : "", detail ? detail : "");
    } else {
        g_fail++;
        printf("FAIL: %s%s%s\n", name, detail ? " — " : "", detail ? detail : "");
    }
    fflush(stdout);
}

static double NowMs() {
    static LARGE_INTEGER freq = {};
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart * 1000.0 / (double)freq.QuadPart;
}

static uint32_t Crc32Bytes(const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= p[i];
        for (int b = 0; b < 8; ++b) crc = (crc & 1u) ? ((crc >> 1) ^ 0xEDB88320u) : (crc >> 1);
    }
    return ~crc;
}

static void CountFilesRecursive(const std::wstring &dir, int &uscCount, int &nirCount) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        std::wstring sub = dir + L"\\" + fd.cFileName;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            CountFilesRecursive(sub, uscCount, nirCount);
        } else {
            size_t len = wcslen(fd.cFileName);
            if (len > 4 && _wcsicmp(fd.cFileName + len - 4, L".usc") == 0) uscCount++;
            else if (len > 4 && _wcsicmp(fd.cFileName + len - 4, L".nir") == 0) nirCount++;
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

static void RemoveTree(const std::wstring &dir) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
            std::wstring sub = dir + L"\\" + fd.cFileName;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) RemoveTree(sub);
            else DeleteFileW(sub.c_str());
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryW(dir.c_str());
}

static ID3DBlob *CompileHlsl(const char *src, const char *entry, const char *target) {
    ID3DBlob *code = nullptr, *err = nullptr;
    HRESULT hr = D3DCompile(src, strlen(src), nullptr, nullptr, nullptr, entry, target,
                            D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err);
    if (FAILED(hr)) {
        if (err) {
            fprintf(stderr, "HLSL compile error (%s %s): %s\n", entry, target, (const char *)err->GetBufferPointer());
            err->Release();
        }
        return nullptr;
    }
    if (err) err->Release();
    return code;
}

struct D12Ctx {
    ID3D12Device *dev = nullptr;
    ID3D12CommandQueue *q = nullptr;
    ID3D12CommandAllocator *ca = nullptr;
    ID3D12GraphicsCommandList *cl = nullptr;
    ID3D12Fence *fence = nullptr;
    HANDLE ev = nullptr;
    uint64_t fval = 0;

    bool Init() {
        IDXGIFactory4 *fac = nullptr;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&fac)))) return false;
        IDXGIAdapter1 *adp = nullptr;
        for (UINT i = 0; fac->EnumAdapters1(i, &adp) == S_OK; ++i) {
            DXGI_ADAPTER_DESC1 desc;
            adp->GetDesc1(&desc);
            if (!(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) break;
            adp->Release();
            adp = nullptr;
        }
        fac->Release();
        if (!adp) return false;
        HRESULT hr = D3D12CreateDevice(adp, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev));
        adp->Release();
        if (FAILED(hr) || !dev) return false;

        D3D12_COMMAND_QUEUE_DESC qd = {};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (FAILED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)))) return false;
        if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&ca)))) return false;
        if (FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, ca, nullptr, IID_PPV_ARGS(&cl)))) return false;
        cl->Close();
        if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) return false;
        ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        return ev != nullptr;
    }

    void Flush() {
        ID3D12CommandList *lists[] = { cl };
        q->ExecuteCommandLists(1, lists);
        fval++;
        q->Signal(fence, fval);
        if (fence->GetCompletedValue() < fval) {
            fence->SetEventOnCompletion(fval, ev);
            WaitForSingleObject(ev, 10000);
        }
    }

    void Shutdown() {
        if (ev) CloseHandle(ev);
        if (fence) fence->Release();
        if (cl) cl->Release();
        if (ca) ca->Release();
        if (q) q->Release();
        if (dev) dev->Release();
    }
};

static ID3D12RootSignature *CreateSimpleRootSig(ID3D12Device *dev, bool withUav) {
    D3D12_ROOT_PARAMETER rp = {};
    D3D12_ROOT_SIGNATURE_DESC rsd = {};
    if (withUav) {
        rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        rp.Descriptor.ShaderRegister = 0;
        rp.Descriptor.RegisterSpace = 0;
        rp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        rsd.NumParameters = 1;
        rsd.pParameters = &rp;
    }
    rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
    ID3DBlob *ser = nullptr, *err = nullptr;
    if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &ser, &err))) {
        if (err) err->Release();
        return nullptr;
    }
    ID3D12RootSignature *rs = nullptr;
    dev->CreateRootSignature(0, ser->GetBufferPointer(), ser->GetBufferSize(), IID_PPV_ARGS(&rs));
    ser->Release();
    return rs;
}

static bool RenderGfxPsoAndReadCenter(D12Ctx &c, ID3D12RootSignature *rs, ID3D12PipelineState *pso, uint8_t outRgba[4]) {
    D3D12_HEAP_PROPERTIES hpDef = { D3D12_HEAP_TYPE_DEFAULT };
    D3D12_HEAP_PROPERTIES hpRb  = { D3D12_HEAP_TYPE_READBACK };

    D3D12_RESOURCE_DESC rtd = {};
    rtd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rtd.Width = 64; rtd.Height = 64; rtd.DepthOrArraySize = 1; rtd.MipLevels = 1;
    rtd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rtd.SampleDesc.Count = 1;
    rtd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

    ID3D12Resource *rt = nullptr;
    if (FAILED(c.dev->CreateCommittedResource(&hpDef, D3D12_HEAP_FLAG_NONE, &rtd,
            D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&rt)))) return false;

    D3D12_RESOURCE_DESC rbd = {};
    rbd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rbd.Width = 64 * 256; rbd.Height = 1; rbd.DepthOrArraySize = 1; rbd.MipLevels = 1;
    rbd.Format = DXGI_FORMAT_UNKNOWN; rbd.SampleDesc.Count = 1;
    rbd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource *rb = nullptr;
    if (FAILED(c.dev->CreateCommittedResource(&hpRb, D3D12_HEAP_FLAG_NONE, &rbd,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rb)))) { rt->Release(); return false; }

    D3D12_DESCRIPTOR_HEAP_DESC dhd = {};
    dhd.NumDescriptors = 1; dhd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    ID3D12DescriptorHeap *rtvHeap = nullptr;
    c.dev->CreateDescriptorHeap(&dhd, IID_PPV_ARGS(&rtvHeap));
    D3D12_CPU_DESCRIPTOR_HANDLE rtvH = rtvHeap->GetCPUDescriptorHandleForHeapStart();
    c.dev->CreateRenderTargetView(rt, nullptr, rtvH);

    c.ca->Reset();
    c.cl->Reset(c.ca, pso);
    float clr[4] = { 0, 0, 0, 1 };
    c.cl->ClearRenderTargetView(rtvH, clr, 0, nullptr);
    c.cl->SetGraphicsRootSignature(rs);
    c.cl->OMSetRenderTargets(1, &rtvH, FALSE, nullptr);
    D3D12_VIEWPORT vp = { 0, 0, 64, 64, 0, 1 };
    D3D12_RECT sc = { 0, 0, 64, 64 };
    c.cl->RSSetViewports(1, &vp);
    c.cl->RSSetScissorRects(1, &sc);
    c.cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    c.cl->DrawInstanced(3, 1, 0, 0);

    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = rt;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    c.cl->ResourceBarrier(1, &b);

    D3D12_TEXTURE_COPY_LOCATION srcLoc = {}, dstLoc = {};
    srcLoc.pResource = rt; srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dstLoc.pResource = rb; dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dstLoc.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    dstLoc.PlacedFootprint.Footprint.Width = 64;
    dstLoc.PlacedFootprint.Footprint.Height = 64;
    dstLoc.PlacedFootprint.Footprint.Depth = 1;
    dstLoc.PlacedFootprint.Footprint.RowPitch = 256;
    c.cl->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
    c.cl->Close();
    c.Flush();

    uint8_t *mapped = nullptr;
    D3D12_RANGE rng = { 0, 64 * 256 };
    rb->Map(0, &rng, (void **)&mapped);
    memcpy(outRgba, mapped + 32 * 256 + 32 * 4, 4);
    D3D12_RANGE empty = { 0, 0 };
    rb->Unmap(0, &empty);

    rtvHeap->Release();
    rb->Release();
    rt->Release();
    return true;
}

static bool DispatchCsPsoAndReadFirst(D12Ctx &c, ID3D12RootSignature *rs, ID3D12PipelineState *pso, uint32_t outVals[4]) {
    D3D12_HEAP_PROPERTIES hpDef = { D3D12_HEAP_TYPE_DEFAULT };
    D3D12_HEAP_PROPERTIES hpRb  = { D3D12_HEAP_TYPE_READBACK };
    D3D12_RESOURCE_DESC bd = {};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = 256; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    ID3D12Resource *uav = nullptr, *rb = nullptr;
    if (FAILED(c.dev->CreateCommittedResource(&hpDef, D3D12_HEAP_FLAG_NONE, &bd,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&uav)))) return false;
    bd.Flags = D3D12_RESOURCE_FLAG_NONE;
    if (FAILED(c.dev->CreateCommittedResource(&hpRb, D3D12_HEAP_FLAG_NONE, &bd,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rb)))) { uav->Release(); return false; }

    c.ca->Reset();
    c.cl->Reset(c.ca, pso);
    c.cl->SetComputeRootSignature(rs);
    c.cl->SetComputeRootUnorderedAccessView(0, uav->GetGPUVirtualAddress());
    c.cl->Dispatch(1, 1, 1);

    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = uav;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    c.cl->ResourceBarrier(1, &b);
    c.cl->CopyBufferRegion(rb, 0, uav, 0, 256);
    c.cl->Close();
    c.Flush();

    uint32_t *mapped = nullptr;
    D3D12_RANGE rng = { 0, 256 };
    rb->Map(0, &rng, (void **)&mapped);
    memcpy(outVals, mapped, 16);
    D3D12_RANGE empty = { 0, 0 };
    rb->Unmap(0, &empty);
    rb->Release();
    uav->Release();
    return true;
}

static std::string MakeComplexVsHlsl(int idx) {
    char buf[1024];
    snprintf(buf, sizeof(buf),
        "struct VSOut { float4 pos : SV_Position; float4 col : TEXCOORD0; };\n"
        "VSOut main(uint vid : SV_VertexID) {\n"
        "  float2 p = (vid == 0) ? float2(-1, -1) : ((vid == 1) ? float2(-1, 3) : float2(3, -1));\n"
        "  VSOut o; o.pos = float4(p, 0.0, 1.0);\n"
        "  float a = %d.0 * 0.07 + 0.15;\n"
        "  o.col = float4(frac(a), frac(a * 1.7 + 0.2), frac(a * 2.3 + 0.4), 1.0);\n"
        "  return o;\n"
        "}\n", idx + 1);
    return buf;
}

static std::string MakeComplexPsHlsl(int idx) {
    char buf[2048];
    snprintf(buf, sizeof(buf),
        "struct VSOut { float4 pos : SV_Position; float4 col : TEXCOORD0; };\n"
        "float4 main(VSOut i) : SV_Target {\n"
        "  float3 v = i.col.rgb + float3(0.%02d, 0.%02d, 0.%02d);\n"
        "  float3 acc = float3(0.0, 0.0, 0.0);\n"
        "  [unroll] for (int k = 1; k <= 8; ++k) {\n"
        "    float f = float(k) * 0.37 + %d.0 * 0.13;\n"
        "    v = float3(sin(v.x * 3.1 + f) * 0.5 + 0.5,\n"
        "               cos(v.y * 2.7 + f) * 0.5 + 0.5,\n"
        "               sin((v.z + v.x) * 2.3 + f) * 0.5 + 0.5);\n"
        "    acc += v * (1.0 / 8.0);\n"
        "  }\n"
        "  return float4(saturate(acc), 1.0);\n"
        "}\n", (idx * 7 + 11) % 90 + 5, (idx * 13 + 17) % 90 + 5, (idx * 19 + 23) % 90 + 5, idx + 1);
    return buf;
}

static std::string MakeComplexCsHlsl(int idx) {
    char buf[2048];
    snprintf(buf, sizeof(buf),
        "RWByteAddressBuffer dst : register(u0);\n"
        "[numthreads(4,1,1)]\n"
        "void main(uint3 tid : SV_DispatchThreadID) {\n"
        "  uint x = tid.x + %uu;\n"
        "  float f = float(x) * 0.25 + %d.0;\n"
        "  [unroll] for (int k = 0; k < 10; ++k) {\n"
        "    f = sin(f * 1.3 + float(k) * 0.4) * 17.0 + cos(f * 0.7) * 9.0 + float(k);\n"
        "    x = (x * 1664525u + 1013904223u) ^ (uint(abs(f) * 100.0) & 0xFFFFu);\n"
        "  }\n"
        "  dst.Store(tid.x * 4u, x);\n"
        "}\n", (unsigned)(idx * 37 + 13), idx + 1);
    return buf;
}

// Run cross-process benchmark workload inside a single clean process
static int RunBenchChild() {
    // 1. Pre-compile HLSL -> DXBC outside driver timer so we measure purely driver compile+link time!
    constexpr int kNumGfx = 10;
    constexpr int kNumCs  = 6;
    constexpr int kNumD11 = 4;
    constexpr int kNumGl4 = 4;

    std::vector<ID3DBlob *> vsBlobs(kNumGfx), psBlobs(kNumGfx), csBlobs(kNumCs);
    for (int i = 0; i < kNumGfx; ++i) {
        std::string vs = MakeComplexVsHlsl(i);
        std::string ps = MakeComplexPsHlsl(i);
        vsBlobs[i] = CompileHlsl(vs.c_str(), "main", "vs_5_0");
        psBlobs[i] = CompileHlsl(ps.c_str(), "main", "ps_5_0");
        if (!vsBlobs[i] || !psBlobs[i]) { fprintf(stderr, "CHILD: HLSL Gfx compile failed\n"); return 10; }
    }
    for (int i = 0; i < kNumCs; ++i) {
        std::string cs = MakeComplexCsHlsl(i);
        csBlobs[i] = CompileHlsl(cs.c_str(), "main", "cs_5_0");
        if (!csBlobs[i]) { fprintf(stderr, "CHILD: HLSL Cs compile failed\n"); return 11; }
    }

    D12Ctx c;
    if (!c.Init()) { fprintf(stderr, "CHILD: D12 Init failed\n"); return 12; }
    ID3D12RootSignature *rsGfx = CreateSimpleRootSig(c.dev, false);
    ID3D12RootSignature *rsCs  = CreateSimpleRootSig(c.dev, true);
    if (!rsGfx || !rsCs) { fprintf(stderr, "CHILD: RootSig failed\n"); return 13; }

    uint64_t checksum = 14695981039346656037ULL;
    auto mixHash = [&](const void *p, size_t n) {
        const uint8_t *b = (const uint8_t *)p;
        for (size_t i = 0; i < n; ++i) { checksum ^= b[i]; checksum *= 1099511628211ULL; }
    };

    // Measure D3D12 Graphics PSO creation (compile-only) + first draw
    double t0 = NowMs();
    double d12GfxPsoMs = 0.0;
    std::vector<ID3D12PipelineState *> gfxPsos(kNumGfx, nullptr);
    for (int i = 0; i < kNumGfx; ++i) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC gd = {};
        gd.pRootSignature = rsGfx;
        gd.VS = { vsBlobs[i]->GetBufferPointer(), vsBlobs[i]->GetBufferSize() };
        gd.PS = { psBlobs[i]->GetBufferPointer(), psBlobs[i]->GetBufferSize() };
        gd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        gd.SampleMask = UINT_MAX;
        gd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        gd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        gd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        gd.NumRenderTargets = 1;
        gd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        gd.SampleDesc.Count = 1;
        double tp = NowMs();
        if (FAILED(c.dev->CreateGraphicsPipelineState(&gd, IID_PPV_ARGS(&gfxPsos[i])))) {
            fprintf(stderr, "CHILD: CreateGraphicsPipelineState %d failed\n", i); return 14;
        }
        d12GfxPsoMs += NowMs() - tp;
        uint8_t px[4] = {};
        if (!RenderGfxPsoAndReadCenter(c, rsGfx, gfxPsos[i], px)) {
            fprintf(stderr, "CHILD: RenderGfxPso %d failed\n", i); return 15;
        }
        mixHash(px, 4);
    }
    double d12GfxMs = NowMs() - t0;

    // Measure D3D12 Compute PSO creation (compile-only) + dispatch
    double t1 = NowMs();
    double d12CsPsoMs = 0.0;
    std::vector<ID3D12PipelineState *> csPsos(kNumCs, nullptr);
    for (int i = 0; i < kNumCs; ++i) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC cd = {};
        cd.pRootSignature = rsCs;
        cd.CS = { csBlobs[i]->GetBufferPointer(), csBlobs[i]->GetBufferSize() };
        double tp = NowMs();
        if (FAILED(c.dev->CreateComputePipelineState(&cd, IID_PPV_ARGS(&csPsos[i])))) {
            fprintf(stderr, "CHILD: CreateComputePipelineState %d failed\n", i); return 16;
        }
        d12CsPsoMs += NowMs() - tp;
        uint32_t vals[4] = {};
        if (!DispatchCsPsoAndReadFirst(c, rsCs, csPsos[i], vals)) {
            fprintf(stderr, "CHILD: DispatchCsPso %d failed\n", i); return 17;
        }
        mixHash(vals, 16);
    }
    double d12CsMs = NowMs() - t1;

    // Query bridge stats right before tearing down D12
    SunxiPvrD12CacheStatsData d12Stats = {};
    HMODULE hUmd = GetModuleHandleW(L"sunxi_gpu_umd.dll");
    if (hUmd) {
        auto pStats = (PFN_SunxiPvrD12CacheStats)GetProcAddress(hUmd, "SunxiPvrD12CacheStats");
        if (pStats) pStats(&d12Stats);
    }

    for (auto *p : gfxPsos) if (p) p->Release();
    for (auto *p : csPsos) if (p) p->Release();
    rsGfx->Release();
    rsCs->Release();
    c.Shutdown();

    // Measure D3D11 shader compile + draw (Layer 1 USC disk cache)
    double d11Ms = 0.0;
    {
        ID3D11Device *d11 = nullptr;
        ID3D11DeviceContext *ctx = nullptr;
        D3D_FEATURE_LEVEL fls[] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1 };
        D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_10_1;
        if (SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
                fls, 2, D3D11_SDK_VERSION, &d11, &fl, &ctx)) && d11 && ctx) {
            D3D11_TEXTURE2D_DESC td = {};
            td.Width = 32; td.Height = 32; td.MipLevels = 1; td.ArraySize = 1;
            td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_RENDER_TARGET;
            ID3D11Texture2D *rt = nullptr, *stg = nullptr;
            ID3D11RenderTargetView *rtv = nullptr;
            d11->CreateTexture2D(&td, nullptr, &rt);
            d11->CreateRenderTargetView(rt, nullptr, &rtv);
            td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            d11->CreateTexture2D(&td, nullptr, &stg);

            double ts = NowMs();
            for (int i = 0; i < kNumD11; ++i) {
                ID3D11VertexShader *vs = nullptr;
                ID3D11PixelShader *ps = nullptr;
                d11->CreateVertexShader(vsBlobs[i]->GetBufferPointer(), vsBlobs[i]->GetBufferSize(), nullptr, &vs);
                d11->CreatePixelShader(psBlobs[i]->GetBufferPointer(), psBlobs[i]->GetBufferSize(), nullptr, &ps);
                float clr[4] = { 0, 0, 0, 1 };
                ctx->ClearRenderTargetView(rtv, clr);
                ctx->OMSetRenderTargets(1, &rtv, nullptr);
                D3D11_VIEWPORT vp = { 0, 0, 32, 32, 0, 1 };
                ctx->RSSetViewports(1, &vp);
                ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                ctx->VSSetShader(vs, nullptr, 0);
                ctx->PSSetShader(ps, nullptr, 0);
                ctx->Draw(3, 0);
                ctx->CopyResource(stg, rt);
                D3D11_MAPPED_SUBRESOURCE ms = {};
                if (SUCCEEDED(ctx->Map(stg, 0, D3D11_MAP_READ, 0, &ms))) {
                    uint8_t px[4];
                    memcpy(px, (uint8_t *)ms.pData + 16 * ms.RowPitch + 16 * 4, 4);
                    mixHash(px, 4);
                    ctx->Unmap(stg, 0);
                }
                if (ps) ps->Release();
                if (vs) vs->Release();
            }
            d11Ms = NowMs() - ts;
            if (stg) stg->Release();
            if (rtv) rtv->Release();
            if (rt) rt->Release();
            ctx->Release();
            d11->Release();
        }
    }

    // Measure OpenGL 4.0 shader compile + draw (Layer 1 USC disk cache in sunxi_gpu_wgl.dll!)
    double gl4Ms = 0.0;
    {
        WNDCLASSW wc = {};
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"SunxiScGlWnd";
        RegisterClassW(&wc);
        HWND hwnd = CreateWindowW(wc.lpszClassName, L"gl", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64,
                                  nullptr, nullptr, wc.hInstance, nullptr);
        HDC hdc = hwnd ? GetDC(hwnd) : nullptr;
        PIXELFORMATDESCRIPTOR pfd = {};
        pfd.nSize = sizeof(pfd); pfd.nVersion = 1;
        pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
        pfd.iPixelType = PFD_TYPE_RGBA; pfd.cColorBits = 32;
        int pf = hdc ? ChoosePixelFormat(hdc, &pfd) : 0;
        if (pf && SetPixelFormat(hdc, pf, &pfd)) {
            HGLRC rc = wglCreateContext(hdc);
            if (rc && wglMakeCurrent(hdc, rc)) {
                auto pCreateShader = (PFN_glCreateShader)wglGetProcAddress("glCreateShader");
                auto pShaderSource = (PFN_glShaderSource)wglGetProcAddress("glShaderSource");
                auto pCompileShader = (PFN_glCompileShader)wglGetProcAddress("glCompileShader");
                auto pGetShaderiv = (PFN_glGetShaderiv)wglGetProcAddress("glGetShaderiv");
                auto pCreateProgram = (PFN_glCreateProgram)wglGetProcAddress("glCreateProgram");
                auto pAttachShader = (PFN_glAttachShader)wglGetProcAddress("glAttachShader");
                auto pLinkProgram = (PFN_glLinkProgram)wglGetProcAddress("glLinkProgram");
                auto pGetProgramiv = (PFN_glGetProgramiv)wglGetProcAddress("glGetProgramiv");
                auto pUseProgram = (PFN_glUseProgram)wglGetProcAddress("glUseProgram");
                auto pDeleteShader = (PFN_glDeleteShader)wglGetProcAddress("glDeleteShader");
                auto pDeleteProgram = (PFN_glDeleteProgram)wglGetProcAddress("glDeleteProgram");
                auto pGenFbo = (PFN_glGenFramebuffers)wglGetProcAddress("glGenFramebuffers");
                auto pBindFbo = (PFN_glBindFramebuffer)wglGetProcAddress("glBindFramebuffer");
                auto pFboTex = (PFN_glFramebufferTexture2D)wglGetProcAddress("glFramebufferTexture2D");
                auto pDelFbo = (PFN_glDeleteFramebuffers)wglGetProcAddress("glDeleteFramebuffers");
                auto pGenVao = (PFN_glGenVertexArrays)wglGetProcAddress("glGenVertexArrays");
                auto pBindVao = (PFN_glBindVertexArray)wglGetProcAddress("glBindVertexArray");
                auto pDelVao = (PFN_glDeleteVertexArrays)wglGetProcAddress("glDeleteVertexArrays");

                if (pCreateShader && pCreateProgram && pGenFbo && pGenVao) {
                    GLuint tex = 0, fbo = 0, vao = 0;
                    glGenTextures(1, &tex);
                    glBindTexture(GL_TEXTURE_2D, tex);
                    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 32, 32, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
                    pGenFbo(1, &fbo);
                    pBindFbo(GL_FRAMEBUFFER, fbo);
                    pFboTex(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
                    pGenVao(1, &vao);
                    pBindVao(vao);
                    glViewport(0, 0, 32, 32);

                    double ts = NowMs();
                    for (int i = 0; i < kNumGl4; ++i) {
                        const char *vsrc =
                            "#version 330 core\n"
                            "out vec3 vcol;\n"
                            "void main() {\n"
                            "  vec2 p = (gl_VertexID == 0) ? vec2(-1,-1) : ((gl_VertexID == 1) ? vec2(-1,3) : vec2(3,-1));\n"
                            "  gl_Position = vec4(p, 0.0, 1.0);\n"
                            "  vcol = vec3(0.2, 0.4, 0.6);\n"
                            "}\n";
                        char fsrc[1024];
                        snprintf(fsrc, sizeof(fsrc),
                            "#version 330 core\n"
                            "in vec3 vcol; out vec4 fragColor;\n"
                            "void main() {\n"
                            "  vec3 v = vcol + vec3(0.%02d, 0.%02d, 0.%02d);\n"
                            "  vec3 acc = vec3(0.0);\n"
                            "  for (int k = 1; k <= 8; ++k) {\n"
                            "    float f = float(k) * 0.41 + %d.0 * 0.19;\n"
                            "    v = vec3(sin(v.x * 3.1 + f)*0.5+0.5, cos(v.y * 2.9 + f)*0.5+0.5, sin((v.z+v.x)*2.1+f)*0.5+0.5);\n"
                            "    acc += v * 0.125;\n"
                            "  }\n"
                            "  fragColor = vec4(clamp(acc, 0.0, 1.0), 1.0);\n"
                            "}\n", (i * 9 + 13) % 90 + 5, (i * 11 + 19) % 90 + 5, (i * 15 + 29) % 90 + 5, i + 1);
                        const char *fp = fsrc;
                        GLuint vs = pCreateShader(GL_VERTEX_SHADER);
                        pShaderSource(vs, 1, &vsrc, nullptr); pCompileShader(vs);
                        GLuint fs = pCreateShader(GL_FRAGMENT_SHADER);
                        pShaderSource(fs, 1, &fp, nullptr); pCompileShader(fs);
                        GLuint prog = pCreateProgram();
                        pAttachShader(prog, vs); pAttachShader(prog, fs); pLinkProgram(prog);
                        pUseProgram(prog);
                        glClearColor(0, 0, 0, 1);
                        glClear(GL_COLOR_BUFFER_BIT);
                        glDrawArrays(GL_TRIANGLES, 0, 3);
                        uint8_t px[4] = {};
                        glReadPixels(16, 16, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
                        mixHash(px, 4);
                        pUseProgram(0);
                        pDeleteProgram(prog); pDeleteShader(vs); pDeleteShader(fs);
                    }
                    gl4Ms = NowMs() - ts;
                    pDelVao(1, &vao); pDelFbo(1, &fbo); glDeleteTextures(1, &tex);
                }
                wglMakeCurrent(nullptr, nullptr);
            }
            if (rc) wglDeleteContext(rc);
        }
        if (hdc && hwnd) ReleaseDC(hwnd, hdc);
        if (hwnd) DestroyWindow(hwnd);
    }

    for (auto *b : vsBlobs) b->Release();
    for (auto *b : psBlobs) b->Release();
    for (auto *b : csBlobs) b->Release();

    printf("BENCH_RESULT d12_pso_ms=%.2f d12_gfx_ms=%.2f d12_cs_ms=%.2f d11_ms=%.2f gl4_ms=%.2f total_ms=%.2f checksum=%016llx usc_hits=%llu usc_misses=%llu usc_disk=%llu nir_hits=%llu nir_misses=%llu nir_disk=%llu\n",
           d12GfxPsoMs + d12CsPsoMs, d12GfxMs, d12CsMs, d11Ms, gl4Ms, d12GfxMs + d12CsMs + d11Ms + gl4Ms,
           (unsigned long long)checksum,
           (unsigned long long)d12Stats.usc_hits, (unsigned long long)d12Stats.usc_misses, (unsigned long long)d12Stats.usc_disk_hits,
           (unsigned long long)d12Stats.nir_hits, (unsigned long long)d12Stats.nir_misses, (unsigned long long)d12Stats.nir_disk_hits);
    fflush(stdout);
    return 0;
}

struct BenchOut {
    bool ok = false;
    double d12PsoMs = 0, d12GfxMs = 0, d12CsMs = 0, d11Ms = 0, gl4Ms = 0, totalMs = 0;
    uint64_t checksum = 0;
    uint64_t uscHits = 0, uscMisses = 0, uscDisk = 0;
    uint64_t nirHits = 0, nirMisses = 0, nirDisk = 0;
};

static BenchOut SpawnBenchChild(const std::wstring &cacheDir) {
    BenchOut out;
    wchar_t exePath[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    std::wstring cmd = std::wstring(L"\"") + exePath + L"\" --bench-child";

    SetEnvironmentVariableW(L"SUNXI_SHADER_CACHE_DIR", cacheDir.c_str());

    SECURITY_ATTRIBUTES sa = { sizeof(sa), nullptr, TRUE };
    HANDLE hRead = nullptr, hWrite = nullptr;
    if (!CreatePipe(&hRead, &hWrite, &sa, 0)) return out;
    SetHandleInformation(hRead, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = hWrite;
    si.hStdError = hWrite;
    PROCESS_INFORMATION pi = {};
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(L'\0');

    if (!CreateProcessW(nullptr, cmdBuf.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi)) {
        CloseHandle(hRead); CloseHandle(hWrite);
        return out;
    }
    CloseHandle(hWrite);

    std::string text;
    char buf[512];
    DWORD got = 0;
    while (ReadFile(hRead, buf, sizeof(buf) - 1, &got, nullptr) && got > 0) {
        buf[got] = '\0';
        text += buf;
    }
    CloseHandle(hRead);
    WaitForSingleObject(pi.hProcess, 60000);
    DWORD exitCode = 1;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    if (exitCode != 0) {
        fprintf(stderr, "Child exited %lu:\n%s\n", exitCode, text.c_str());
        return out;
    }
    const char *p = strstr(text.c_str(), "BENCH_RESULT ");
    if (p) {
        unsigned long long csum = 0, uh = 0, um = 0, ud = 0, nh = 0, nm = 0, nd = 0;
        if (sscanf(p,
            "BENCH_RESULT d12_pso_ms=%lf d12_gfx_ms=%lf d12_cs_ms=%lf d11_ms=%lf gl4_ms=%lf total_ms=%lf checksum=%llx usc_hits=%llu usc_misses=%llu usc_disk=%llu nir_hits=%llu nir_misses=%llu nir_disk=%llu",
            &out.d12PsoMs, &out.d12GfxMs, &out.d12CsMs, &out.d11Ms, &out.gl4Ms, &out.totalMs,
            &csum, &uh, &um, &ud, &nh, &nm, &nd) == 13) {
            out.checksum = csum;
            out.uscHits = uh; out.uscMisses = um; out.uscDisk = ud;
            out.nirHits = nh; out.nirMisses = nm; out.nirDisk = nd;
            out.ok = true;
        }
    }
    return out;
}

int wmain(int argc, wchar_t **argv) {
    if (argc >= 2 && wcscmp(argv[1], L"--bench-child") == 0) {
        return RunBenchChild();
    }

    printf("=== g1-shader-cache-test (#59 Full-Stack Persistent Shader / PSO Cache) ===\n");

    // Isolate cache directory for deterministic tests
    wchar_t tempDir[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tempDir);
    std::wstring cacheDir = std::wstring(tempDir) + L"SunxiScTest59";
    RemoveTree(cacheDir);
    CreateDirectoryW(cacheDir.c_str(), nullptr);
    SetEnvironmentVariableW(L"SUNXI_SHADER_CACHE_DIR", cacheDir.c_str());

    D12Ctx c;
    Check(c.Init(), "T0_D12Init");
    if (!c.dev) return 1;

    // -------------------------------------------------------------------------
    // Test 1: CheckFeatureSupport(D3D12_FEATURE_SHADER_CACHE)
    // -------------------------------------------------------------------------
    {
        D3D12_FEATURE_DATA_SHADER_CACHE sc = {};
        HRESULT hr = c.dev->CheckFeatureSupport(D3D12_FEATURE_SHADER_CACHE, &sc, sizeof(sc));
        char det[256];
        snprintf(det, sizeof(det), "hr=0x%08X flags=0x%X (SINGLE_PSO=%d LIBRARY=%d DRIVER_MANAGED=%d CTRL_CLEAR=%d SESS_DEL=%d)",
                 (unsigned)hr, (unsigned)sc.SupportFlags,
                 !!(sc.SupportFlags & D3D12_SHADER_CACHE_SUPPORT_SINGLE_PSO),
                 !!(sc.SupportFlags & D3D12_SHADER_CACHE_SUPPORT_LIBRARY),
                 !!(sc.SupportFlags & D3D12_SHADER_CACHE_SUPPORT_DRIVER_MANAGED_CACHE),
                 !!(sc.SupportFlags & 0x20u),
                 !!(sc.SupportFlags & 0x40u));
        bool ok = SUCCEEDED(hr) &&
                  (sc.SupportFlags & D3D12_SHADER_CACHE_SUPPORT_SINGLE_PSO) &&
                  (sc.SupportFlags & D3D12_SHADER_CACHE_SUPPORT_LIBRARY) &&
                  (sc.SupportFlags & D3D12_SHADER_CACHE_SUPPORT_DRIVER_MANAGED_CACHE) &&
                  (sc.SupportFlags & 0x20u);
        Check(ok, "T1_FeatureShaderCache", det);
    }

    // Build reference shaders & root signatures
    ID3D12RootSignature *rsGfx = CreateSimpleRootSig(c.dev, false);
    ID3D12RootSignature *rsCs  = CreateSimpleRootSig(c.dev, true);
    std::string vsSrc = MakeComplexVsHlsl(0);
    std::string psSrc = MakeComplexPsHlsl(0);
    std::string csSrc = MakeComplexCsHlsl(0);
    ID3DBlob *vsB = CompileHlsl(vsSrc.c_str(), "main", "vs_5_0");
    ID3DBlob *psB = CompileHlsl(psSrc.c_str(), "main", "ps_5_0");
    ID3DBlob *csB = CompileHlsl(csSrc.c_str(), "main", "cs_5_0");

    D3D12_GRAPHICS_PIPELINE_STATE_DESC gd = {};
    gd.pRootSignature = rsGfx;
    gd.VS = { vsB->GetBufferPointer(), vsB->GetBufferSize() };
    gd.PS = { psB->GetBufferPointer(), psB->GetBufferSize() };
    gd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    gd.SampleMask = UINT_MAX;
    gd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    gd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    gd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    gd.NumRenderTargets = 1;
    gd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    gd.SampleDesc.Count = 1;

    D3D12_COMPUTE_PIPELINE_STATE_DESC cd = {};
    cd.pRootSignature = rsCs;
    cd.CS = { csB->GetBufferPointer(), csB->GetBufferSize() };

    ID3D12PipelineState *gfxPso = nullptr, *csPso = nullptr;
    c.dev->CreateGraphicsPipelineState(&gd, IID_PPV_ARGS(&gfxPso));
    c.dev->CreateComputePipelineState(&cd, IID_PPV_ARGS(&csPso));

    uint8_t refPx[4] = {};
    uint32_t refCs[4] = {};
    RenderGfxPsoAndReadCenter(c, rsGfx, gfxPso, refPx);
    DispatchCsPsoAndReadFirst(c, rsCs, csPso, refCs);

    // -------------------------------------------------------------------------
    // Test 2: GetCachedBlob + CachedPSO round-trip (Graphics & Compute)
    // -------------------------------------------------------------------------
    {
        ID3DBlob *gfxBlob = nullptr, *csBlob = nullptr;
        HRESULT hr1 = gfxPso->GetCachedBlob(&gfxBlob);
        HRESULT hr2 = csPso->GetCachedBlob(&csBlob);
        bool ok = SUCCEEDED(hr1) && SUCCEEDED(hr2) && gfxBlob && csBlob &&
                  gfxBlob->GetBufferSize() > 0 && csBlob->GetBufferSize() > 0;
        uint8_t gotPx[4] = {};
        uint32_t gotCs[4] = {};
        if (ok) {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC gd2 = gd;
            gd2.CachedPSO.pCachedBlob = gfxBlob->GetBufferPointer();
            gd2.CachedPSO.CachedBlobSizeInBytes = gfxBlob->GetBufferSize();
            ID3D12PipelineState *gfxPso2 = nullptr;
            HRESULT hr3 = c.dev->CreateGraphicsPipelineState(&gd2, IID_PPV_ARGS(&gfxPso2));

            D3D12_COMPUTE_PIPELINE_STATE_DESC cd2 = cd;
            cd2.CachedPSO.pCachedBlob = csBlob->GetBufferPointer();
            cd2.CachedPSO.CachedBlobSizeInBytes = csBlob->GetBufferSize();
            ID3D12PipelineState *csPso2 = nullptr;
            HRESULT hr4 = c.dev->CreateComputePipelineState(&cd2, IID_PPV_ARGS(&csPso2));

            ok = SUCCEEDED(hr3) && SUCCEEDED(hr4) && gfxPso2 && csPso2 &&
                 RenderGfxPsoAndReadCenter(c, rsGfx, gfxPso2, gotPx) &&
                 DispatchCsPsoAndReadFirst(c, rsCs, csPso2, gotCs) &&
                 memcmp(refPx, gotPx, 4) == 0 && memcmp(refCs, gotCs, 16) == 0;
            if (gfxPso2) gfxPso2->Release();
            if (csPso2) csPso2->Release();
        }
        char det[256];
        snprintf(det, sizeof(det), "gfxBlob=%zuB csBlob=%zuB px=(%u,%u,%u,%u) cs0=0x%08X",
                 gfxBlob ? gfxBlob->GetBufferSize() : 0, csBlob ? csBlob->GetBufferSize() : 0,
                 gotPx[0], gotPx[1], gotPx[2], gotPx[3], gotCs[0]);
        Check(ok, "T2_GetCachedBlobRoundTrip", det);
        if (gfxBlob) gfxBlob->Release();
        if (csBlob) csBlob->Release();
    }

    // -------------------------------------------------------------------------
    // Test 3: ID3D12Device1::CreatePipelineLibrary -> Store -> Serialize -> Reload -> Load
    //         + Corruption & DriverVersionMismatch validation
    // -------------------------------------------------------------------------
    {
        ID3D12Device1 *dev1 = nullptr;
        HRESULT hrQ = c.dev->QueryInterface(IID_PPV_ARGS(&dev1));
        bool okLib = false, okCorrupt = false, okMismatch = false;
        size_t serSize = 0;
        HRESULT hrCorrupt = S_OK, hrMismatch = S_OK;
        if (SUCCEEDED(hrQ) && dev1) {
            ID3D12PipelineLibrary *lib1 = nullptr;
            HRESULT hrC = dev1->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&lib1));
            if (SUCCEEDED(hrC) && lib1) {
                HRESULT hrS1 = lib1->StorePipeline(L"GfxPso0", gfxPso);
                HRESULT hrS2 = lib1->StorePipeline(L"CsPso0", csPso);
                serSize = lib1->GetSerializedSize();
                std::vector<uint8_t> blob(serSize, 0);
                HRESULT hrSer = (serSize > 0) ? lib1->Serialize(blob.data(), serSize) : E_FAIL;
                lib1->Release();

                if (SUCCEEDED(hrS1) && SUCCEEDED(hrS2) && SUCCEEDED(hrSer)) {
                    ID3D12PipelineLibrary *lib2 = nullptr;
                    HRESULT hrR = dev1->CreatePipelineLibrary(blob.data(), blob.size(), IID_PPV_ARGS(&lib2));
                    if (SUCCEEDED(hrR) && lib2) {
                        ID3D12PipelineState *lg = nullptr, *lc = nullptr;
                        HRESULT hrLG = lib2->LoadGraphicsPipeline(L"GfxPso0", &gd, IID_PPV_ARGS(&lg));
                        HRESULT hrLC = lib2->LoadComputePipeline(L"CsPso0", &cd, IID_PPV_ARGS(&lc));
                        uint8_t gotPx[4] = {};
                        uint32_t gotCs[4] = {};
                        okLib = SUCCEEDED(hrLG) && SUCCEEDED(hrLC) && lg && lc &&
                                RenderGfxPsoAndReadCenter(c, rsGfx, lg, gotPx) &&
                                DispatchCsPsoAndReadFirst(c, rsCs, lc, gotCs) &&
                                memcmp(refPx, gotPx, 4) == 0 && memcmp(refCs, gotCs, 16) == 0;
                        if (lg) lg->Release();
                        if (lc) lc->Release();
                        lib2->Release();
                    }

                    // Test 3b: Corrupt blob must be rejected
                    std::vector<uint8_t> badBlob = blob;
                    if (badBlob.size() > 8) badBlob[badBlob.size() - 4] ^= 0xFF;
                    ID3D12PipelineLibrary *libBad = nullptr;
                    hrCorrupt = dev1->CreatePipelineLibrary(badBlob.data(), badBlob.size(), IID_PPV_ARGS(&libBad));
                    okCorrupt = FAILED(hrCorrupt);
                    if (libBad) libBad->Release();

                    // Test 3c: Tamper inner 'SXPL' DriverStamp with valid inner CRC32 -> DriverVersionMismatch or runtime rejection
                    std::vector<uint8_t> verBlob = blob;
                    const uint32_t sxplMagic = 0x4C505853u;
                    for (size_t off = 0; off + 32 <= verBlob.size(); ++off) {
                        uint32_t m = 0;
                        memcpy(&m, verBlob.data() + off, 4);
                        if (m == sxplMagic) {
                            uint32_t totalBytes = 0;
                            memcpy(&totalBytes, verBlob.data() + off + 20, 4);
                            if (totalBytes >= 32 && off + totalBytes <= verBlob.size()) {
                                // Flip DriverStamp (offset +8, 8 bytes)
                                verBlob[off + 8] ^= 0x5Au;
                                // Recompute inner CRC32 (offset +24)
                                uint32_t zero = 0;
                                memcpy(verBlob.data() + off + 24, &zero, 4);
                                uint32_t crc = Crc32Bytes(verBlob.data() + off, totalBytes);
                                memcpy(verBlob.data() + off + 24, &crc, 4);
                                break;
                            }
                        }
                    }
                    ID3D12PipelineLibrary *libVer = nullptr;
                    hrMismatch = dev1->CreatePipelineLibrary(verBlob.data(), verBlob.size(), IID_PPV_ARGS(&libVer));
                    okMismatch = FAILED(hrMismatch);
                    if (libVer) libVer->Release();
                }
            }
            dev1->Release();
        }
        char det[256];
        snprintf(det, sizeof(det), "serSize=%zuB corrupt_hr=0x%08X mismatch_hr=0x%08X",
                 serSize, (unsigned)hrCorrupt, (unsigned)hrMismatch);
        Check(okLib, "T3a_PipelineLibraryRoundTrip", det);
        Check(okCorrupt && okMismatch, "T3b_PipelineLibraryValidation", det);
    }

    // -------------------------------------------------------------------------
    // Test 4: ID3D12Device9::ShaderCacheControl + Driver CacheControl (DISABLE / ENABLE / CLEAR)
    // -------------------------------------------------------------------------
    {
        int uscBefore = 0, nirBefore = 0;
        CountFilesRecursive(cacheDir, uscBefore, nirBefore);

        ID3D12Device9 *dev9 = nullptr;
        HRESULT hr9 = c.dev->QueryInterface(IID_PPV_ARGS(&dev9));
        bool okCtrl = false;
        int uscAfter = 0, nirAfter = 0;
        char det[320];
        if (SUCCEEDED(hr9) && dev9) {
            HRESULT hClr = dev9->ShaderCacheControl(
                D3D12_SHADER_CACHE_KIND_FLAG_IMPLICIT_DRIVER_MANAGED,
                D3D12_SHADER_CACHE_CONTROL_FLAG_CLEAR);
            if (SUCCEEDED(hClr)) {
                HRESULT hDis = dev9->ShaderCacheControl(
                    D3D12_SHADER_CACHE_KIND_FLAG_IMPLICIT_DRIVER_MANAGED,
                    D3D12_SHADER_CACHE_CONTROL_FLAG_DISABLE);
                HRESULT hEn = dev9->ShaderCacheControl(
                    D3D12_SHADER_CACHE_KIND_FLAG_IMPLICIT_DRIVER_MANAGED,
                    D3D12_SHADER_CACHE_CONTROL_FLAG_ENABLE);
                CountFilesRecursive(cacheDir, uscAfter, nirAfter);
                okCtrl = SUCCEEDED(hDis) && SUCCEEDED(hEn) &&
                         (uscBefore > 0) && (nirBefore > 0) && (uscAfter == 0) && (nirAfter == 0);
                snprintf(det, sizeof(det), "dev9=OK(clr=0,dis=0x%X,en=0x%X) before=(usc:%d,nir:%d) after=(usc:%d,nir:%d)",
                         (unsigned)hDis, (unsigned)hEn, uscBefore, nirBefore, uscAfter, nirAfter);
            } else if (hClr == (HRESULT)0x887A002Du /* DXGI_ERROR_ACCESS_DENIED when OS DevMode=off */) {
                // Verify the UMD cache control backend directly (DISABLE -> CLEAR -> ENABLE)
                HMODULE hUmd = GetModuleHandleW(L"sunxi_gpu_umd.dll");
                auto pCtrl = hUmd ? (PFN_SunxiPvrD12CacheControl)GetProcAddress(hUmd, "SunxiPvrD12CacheControl") : nullptr;
                if (pCtrl) {
                    pCtrl(1u /* DISABLE */);
                    pCtrl(4u /* CLEAR */);
                    pCtrl(2u /* ENABLE */);
                    CountFilesRecursive(cacheDir, uscAfter, nirAfter);
                    okCtrl = (uscBefore > 0) && (nirBefore > 0) && (uscAfter == 0) && (nirAfter == 0);
                    snprintf(det, sizeof(det), "dev9_gate=0x887A002D(DevMode=off), umd_ctrl=OK before=(usc:%d,nir:%d) after=(usc:%d,nir:%d)",
                             uscBefore, nirBefore, uscAfter, nirAfter);
                } else {
                    snprintf(det, sizeof(det), "dev9=0x887A002D, umd SunxiPvrD12CacheControl missing");
                }
            } else {
                snprintf(det, sizeof(det), "dev9 clr=0x%08X before=(usc:%d,nir:%d)", (unsigned)hClr, uscBefore, nirBefore);
            }
            dev9->Release();
        } else {
            snprintf(det, sizeof(det), "QI(ID3D12Device9)=0x%08X before=(usc:%d,nir:%d)", (unsigned)hr9, uscBefore, nirBefore);
        }
        Check(okCtrl, "T4_ShaderCacheControlClear", det);
    }

    gfxPso->Release(); csPso->Release();
    rsGfx->Release(); rsCs->Release();
    vsB->Release(); psB->Release(); csB->Release();
    c.Shutdown();

    // -------------------------------------------------------------------------
    // Test 5: Cross-Process Cold vs Warm Persistent Disk Cache Benchmark
    //         (10 D3D12 Gfx + 6 D3D12 CS + 4 D3D11 + 4 OpenGL 4.0 = 24 shaders)
    // -------------------------------------------------------------------------
    RemoveTree(cacheDir);
    CreateDirectoryW(cacheDir.c_str(), nullptr);

    BenchOut cold = SpawnBenchChild(cacheDir);
    int uscColdFiles = 0, nirColdFiles = 0;
    CountFilesRecursive(cacheDir, uscColdFiles, nirColdFiles);
    {
        char det[256];
        snprintf(det, sizeof(det), "total=%.2fms (d12_gfx=%.2f d12_cs=%.2f d11=%.2f gl4=%.2f) files=(usc:%d,nir:%d) csum=%016llx",
                 cold.totalMs, cold.d12GfxMs, cold.d12CsMs, cold.d11Ms, cold.gl4Ms,
                 uscColdFiles, nirColdFiles, (unsigned long long)cold.checksum);
        Check(cold.ok && uscColdFiles >= 20 && nirColdFiles >= 16, "T5a_ColdStartCachePopulated", det);
    }

    BenchOut warm = SpawnBenchChild(cacheDir);
    {
        double speedupTotal = (warm.totalMs > 0.01) ? (cold.totalMs / warm.totalMs) : 0.0;
        double speedupPso   = (warm.d12PsoMs > 0.01) ? (cold.d12PsoMs / warm.d12PsoMs) : 0.0;
        double speedupD12   = ((warm.d12GfxMs + warm.d12CsMs) > 0.01)
                              ? ((cold.d12GfxMs + cold.d12CsMs) / (warm.d12GfxMs + warm.d12CsMs)) : 0.0;
        double speedupD11   = (warm.d11Ms > 0.01) ? (cold.d11Ms / warm.d11Ms) : 0.0;
        double speedupGl4   = (warm.gl4Ms > 0.01) ? (cold.gl4Ms / warm.gl4Ms) : 0.0;
        char det[384];
        snprintf(det, sizeof(det),
                 "PSO %.2f->%.2fms (%.2fx) | total %.2f->%.2fms (%.2fx | D12 %.2fx | D11 %.2fx | GL4 %.2fx) disk_hits=(usc:%llu,nir:%llu) csum_match=%d",
                 cold.d12PsoMs, warm.d12PsoMs, speedupPso,
                 cold.totalMs, warm.totalMs, speedupTotal, speedupD12, speedupD11, speedupGl4,
                 (unsigned long long)warm.uscDisk, (unsigned long long)warm.nirDisk,
                 (cold.checksum == warm.checksum) ? 1 : 0);
        bool okWarm = warm.ok &&
                      (cold.checksum == warm.checksum) &&
                      (warm.uscDisk >= 16) &&
                      (warm.nirDisk >= 16) &&
                      (warm.totalMs < cold.totalMs);
        Check(okWarm, "T5b_WarmStartCrossProcessSpeedup", det);
    }

    RemoveTree(cacheDir);

    printf("\nSUMMARY: %d PASS, %d FAIL\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
