/* SPDX-License-Identifier: GPL-2.0-or-later */
// Comprehensive D3D12 hardware smoke test for sunxi_gpu (PowerVR BXM-4-64 MC1, WDDM 2.1 + GpuMmu).
// usage: g1-d3d12-smoke.exe [hw|warp]
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <d3dcompiler.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <vector>

static ID3DBlob *compileHlsl(const char *src, const char *entry, const char *target)
{
    ID3DBlob *blob = nullptr, *err = nullptr;
    HRESULT hr = D3DCompile(src, std::strlen(src), nullptr, nullptr, nullptr, entry, target, 0, 0, &blob, &err);
    if (FAILED(hr)) {
        if (err) {
            std::printf("  HLSL %s/%s error: %.*s\n", entry, target, (int)err->GetBufferSize(), (const char *)err->GetBufferPointer());
            err->Release();
        }
        return nullptr;
    }
    if (err) err->Release();
    return blob;
}

static HRESULT createBufferWithFlags(ID3D12Device *dev, D3D12_HEAP_TYPE heapType, UINT64 size,
                                     D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state,
                                     ID3D12Resource **out)
{
    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = heapType;
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = size;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_UNKNOWN;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    rd.Flags = flags;
    return dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr,
                                        __uuidof(ID3D12Resource), (void **)out);
}

static int g_pass = 0, g_fail = 0;

static void report(bool ok, const char *name, const char *detail = "")
{
    if (ok) ++g_pass; else ++g_fail;
    std::printf("[%s] %-42s %s\n", ok ? "PASS" : "FAIL", name, detail);
}

static IDXGIAdapter1 *findAdapter(bool warp)
{
    IDXGIFactory4 *f = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory4), (void **)&f))) return nullptr;
    IDXGIAdapter1 *adp = nullptr, *found = nullptr;
    if (warp) {
        f->EnumWarpAdapter(__uuidof(IDXGIAdapter1), (void **)&found);
    } else {
        for (UINT i = 0; f->EnumAdapters1(i, &adp) == S_OK; ++i) {
            DXGI_ADAPTER_DESC1 d = {};
            adp->GetDesc1(&d);
            if (!found && (wcsstr(d.Description, L"PowerVR") || wcsstr(d.Description, L"Allwinner"))) found = adp;
            else adp->Release();
        }
    }
    f->Release();
    return found;
}

static HRESULT createBuffer(ID3D12Device *dev, D3D12_HEAP_TYPE heapType, UINT64 size,
                            D3D12_RESOURCE_STATES state, ID3D12Resource **out)
{
    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = heapType;
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = size;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_UNKNOWN;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    return dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr,
                                        __uuidof(ID3D12Resource), (void **)out);
}

int main(int argc, char **argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    const bool warp = argc > 1 && !std::strcmp(argv[1], "warp");
    IDXGIAdapter1 *adp = findAdapter(warp);
    if (!adp) { report(false, "EnumAdapter", "not found"); return 1; }
    DXGI_ADAPTER_DESC1 desc = {};
    adp->GetDesc1(&desc);
    std::printf("Adapter: %ls\n", desc.Description);

    ID3D12Device *dev = nullptr;
    HRESULT hr = D3D12CreateDevice(adp, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), (void **)&dev);
    char msg[160];
    std::snprintf(msg, sizeof msg, "hr=0x%08lx", (unsigned long)hr);
    report(SUCCEEDED(hr) && dev != nullptr, "D3D12CreateDevice FL 11_0", msg);
    if (!dev) { adp->Release(); return 1; }

    // 1. Feature / Architecture queries
    D3D12_FEATURE_DATA_ARCHITECTURE arch = {};
    hr = dev->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE, &arch, sizeof arch);
    std::snprintf(msg, sizeof msg, "hr=0x%08lx TBDR=%d UMA=%d CC=%d",
                  (unsigned long)hr, arch.TileBasedRenderer, arch.UMA, arch.CacheCoherentUMA);
    report(SUCCEEDED(hr) && arch.UMA, "CheckFeatureSupport ARCHITECTURE", msg);

    D3D12_FEATURE_DATA_GPU_VIRTUAL_ADDRESS_SUPPORT va = {};
    hr = dev->CheckFeatureSupport(D3D12_FEATURE_GPU_VIRTUAL_ADDRESS_SUPPORT, &va, sizeof va);
    std::snprintf(msg, sizeof msg, "hr=0x%08lx resBits=%u procBits=%u",
                  (unsigned long)hr, va.MaxGPUVirtualAddressBitsPerResource, va.MaxGPUVirtualAddressBitsPerProcess);
    report(SUCCEEDED(hr) && va.MaxGPUVirtualAddressBitsPerResource >= 32, "CheckFeatureSupport GPUVA", msg);

    // 2. Create DIRECT, COMPUTE, COPY command queues (nodes 0, 1, 2)
    ID3D12CommandQueue *qDirect = nullptr, *qCompute = nullptr, *qCopy = nullptr;
    D3D12_COMMAND_QUEUE_DESC qd = {};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    hr = dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), (void **)&qDirect);
    std::snprintf(msg, sizeof msg, "hr=0x%08lx", (unsigned long)hr);
    report(SUCCEEDED(hr) && qDirect, "CreateCommandQueue DIRECT (node 0)", msg);

    qd.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
    hr = dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), (void **)&qCompute);
    std::snprintf(msg, sizeof msg, "hr=0x%08lx", (unsigned long)hr);
    report(SUCCEEDED(hr) && qCompute, "CreateCommandQueue COMPUTE (node 1)", msg);

    qd.Type = D3D12_COMMAND_LIST_TYPE_COPY;
    hr = dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), (void **)&qCopy);
    std::snprintf(msg, sizeof msg, "hr=0x%08lx", (unsigned long)hr);
    report(SUCCEEDED(hr) && qCopy, "CreateCommandQueue COPY (node 2)", msg);

    // 3. Committed resources (UPLOAD -> DEFAULT -> READBACK) + GPU VAs
    ID3D12Resource *up = nullptr, *def = nullptr, *rb = nullptr;
    const UINT64 bufSize = 16384;
    hr = createBuffer(dev, D3D12_HEAP_TYPE_UPLOAD, bufSize, D3D12_RESOURCE_STATE_GENERIC_READ, &up);
    HRESULT hr2 = createBuffer(dev, D3D12_HEAP_TYPE_DEFAULT, bufSize, D3D12_RESOURCE_STATE_COPY_DEST, &def);
    HRESULT hr3 = createBuffer(dev, D3D12_HEAP_TYPE_READBACK, bufSize, D3D12_RESOURCE_STATE_COPY_DEST, &rb);
    std::snprintf(msg, sizeof msg, "hr=0x%lx/0x%lx/0x%lx va=0x%llx/0x%llx/0x%llx",
                  (unsigned long)hr, (unsigned long)hr2, (unsigned long)hr3,
                  up ? (unsigned long long)up->GetGPUVirtualAddress() : 0ULL,
                  def ? (unsigned long long)def->GetGPUVirtualAddress() : 0ULL,
                  rb ? (unsigned long long)rb->GetGPUVirtualAddress() : 0ULL);
    report(SUCCEEDED(hr) && SUCCEEDED(hr2) && SUCCEEDED(hr3) &&
           up->GetGPUVirtualAddress() != 0 && def->GetGPUVirtualAddress() != 0 && rb->GetGPUVirtualAddress() != 0,
           "CreateCommittedResource + 40-bit GPU VA", msg);

    // 4. Fill UPLOAD buffer, copy UPLOAD -> DEFAULT -> READBACK via DIRECT queue, wait on Fence
    ID3D12CommandAllocator *alloc = nullptr;
    ID3D12GraphicsCommandList *cl = nullptr;
    ID3D12Fence *fence = nullptr;
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    UINT64 fenceVal = 0;

    if (up && def && rb && qDirect) {
        uint32_t *upPtr = nullptr;
        hr = up->Map(0, nullptr, (void **)&upPtr);
        if (SUCCEEDED(hr) && upPtr) {
            for (UINT i = 0; i < bufSize / 4; ++i) upPtr[i] = 0x53580000u ^ (i * 2654435761u);
            up->Unmap(0, nullptr);
        }
        dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), (void **)&alloc);
        dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, __uuidof(ID3D12GraphicsCommandList), (void **)&cl);
        dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void **)&fence);

        if (cl && fence) {
            cl->CopyBufferRegion(def, 0, up, 0, bufSize);
            D3D12_RESOURCE_BARRIER b = {};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = def;
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            cl->ResourceBarrier(1, &b);
            cl->CopyBufferRegion(rb, 0, def, 0, bufSize);
            cl->Close();

            ID3D12CommandList *lists[] = { cl };
            qDirect->ExecuteCommandLists(1, lists);
            hr = qDirect->Signal(fence, ++fenceVal);
            if (SUCCEEDED(hr) && fence->GetCompletedValue() < fenceVal) {
                fence->SetEventOnCompletion(fenceVal, ev);
                WaitForSingleObject(ev, 5000);
            }
            const UINT64 done = fence->GetCompletedValue();
            std::snprintf(msg, sizeof msg, "signalHr=0x%08lx done=%llu expected=%llu",
                          (unsigned long)hr, (unsigned long long)done, (unsigned long long)fenceVal);
            report(SUCCEEDED(hr) && done >= fenceVal, "ExecuteCommandLists + Monitored Fence", msg);

            const uint32_t *rbPtr = nullptr;
            D3D12_RANGE r = { 0, (SIZE_T)bufSize };
            hr = rb->Map(0, &r, (void **)&rbPtr);
            UINT bad = 0;
            if (SUCCEEDED(hr) && rbPtr) {
                for (UINT i = 0; i < bufSize / 4; ++i) {
                    if (rbPtr[i] != (0x53580000u ^ (i * 2654435761u))) ++bad;
                }
                D3D12_RANGE w = { 0, 0 };
                rb->Unmap(0, &w);
            } else {
                bad = 9999;
            }
            std::snprintf(msg, sizeof msg, "bad=%u/%u", bad, (unsigned)(bufSize / 4));
            report(bad == 0, "CopyBufferRegion 16 KiB roundtrip", msg);
        }
    }

    // 5. 2D RenderTarget texture + RTV descriptor heap + ClearRenderTargetView + CopyTextureRegion -> READBACK
    if (qDirect && alloc && cl && fence) {
        ID3D12Resource *rt = nullptr, *texRb = nullptr;
        ID3D12DescriptorHeap *rtvHeap = nullptr;
        D3D12_HEAP_PROPERTIES hpDef = {}; hpDef.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC td = {};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = 64; td.Height = 64; td.DepthOrArraySize = 1; td.MipLevels = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        hr = dev->CreateCommittedResource(&hpDef, D3D12_HEAP_FLAG_NONE, &td,
                                          D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                          __uuidof(ID3D12Resource), (void **)&rt);
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {};
        UINT numRows = 0; UINT64 rowSize = 0, totalBytes = 0;
        dev->GetCopyableFootprints(&td, 0, 1, 0, &fp, &numRows, &rowSize, &totalBytes);
        HRESULT hrRb = createBuffer(dev, D3D12_HEAP_TYPE_READBACK, totalBytes, D3D12_RESOURCE_STATE_COPY_DEST, &texRb);
        D3D12_DESCRIPTOR_HEAP_DESC hd = {};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        hd.NumDescriptors = 1;
        HRESULT hrH = dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&rtvHeap);

        bool texOk = false;
        uint8_t px[4] = {};
        if (SUCCEEDED(hr) && SUCCEEDED(hrRb) && SUCCEEDED(hrH)) {
            D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
            dev->CreateRenderTargetView(rt, nullptr, rtv);
            alloc->Reset();
            cl->Reset(alloc, nullptr);
            const float clr[4] = { 0.25f, 0.50f, 0.75f, 1.0f };
            cl->ClearRenderTargetView(rtv, clr, 0, nullptr);
            D3D12_RESOURCE_BARRIER b = {};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = rt;
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            cl->ResourceBarrier(1, &b);
            D3D12_TEXTURE_COPY_LOCATION dstLoc = {}, srcLoc = {};
            dstLoc.pResource = texRb;
            dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            dstLoc.PlacedFootprint = fp;
            srcLoc.pResource = rt;
            srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            srcLoc.SubresourceIndex = 0;
            cl->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
            cl->Close();

            ID3D12CommandList *lists[] = { cl };
            qDirect->ExecuteCommandLists(1, lists);
            qDirect->Signal(fence, ++fenceVal);
            if (fence->GetCompletedValue() < fenceVal) {
                fence->SetEventOnCompletion(fenceVal, ev);
                WaitForSingleObject(ev, 5000);
            }
            const uint8_t *p = nullptr;
            D3D12_RANGE rr = { 0, (SIZE_T)totalBytes };
            if (SUCCEEDED(texRb->Map(0, &rr, (void **)&p)) && p) {
                std::memcpy(px, p + 32 * fp.Footprint.RowPitch + 32 * 4, 4);
                texOk = (px[0] >= 62 && px[0] <= 66 && px[1] >= 126 && px[1] <= 130 &&
                         px[2] >= 190 && px[2] <= 194 && px[3] == 255);
                D3D12_RANGE ww = { 0, 0 };
                texRb->Unmap(0, &ww);
            }
        }
        std::snprintf(msg, sizeof msg, "rtHr=0x%lx px=(%u,%u,%u,%u) pitch=%u",
                      (unsigned long)hr, px[0], px[1], px[2], px[3], fp.Footprint.RowPitch);
        report(texOk, "ClearRenderTargetView + CopyTextureRegion", msg);
        if (rtvHeap) rtvHeap->Release();
        if (texRb) texRb->Release();
        if (rt) rt->Release();
    }

    auto flushAndWait = [&](ID3D12CommandQueue *q) {
        ID3D12CommandList *lists[] = { cl };
        q->ExecuteCommandLists(1, lists);
        q->Signal(fence, ++fenceVal);
        if (fence->GetCompletedValue() < fenceVal) {
            fence->SetEventOnCompletion(fenceVal, ev);
            WaitForSingleObject(ev, 10000);
        }
    };

    // 6. Real Hardware DX12 Compute Shader (cs_5_0): Root Constants + Root SRV + Root UAV
    if (qDirect && alloc && cl && fence) {
        const char *csHlsl = R"(
            cbuffer Params : register(b0) { uint scale; uint bias; uint count; uint pad; };
            StructuredBuffer<uint> InBuf : register(t0);
            RWStructuredBuffer<uint> OutBuf : register(u0);
            [numthreads(64, 1, 1)]
            void main(uint3 tid : SV_DispatchThreadID) {
                uint i = tid.x;
                if (i < count) {
                    OutBuf[i] = InBuf[i] * scale + bias + (i ^ 0x5Au);
                }
            }
        )";
        ID3DBlob *csBlob = compileHlsl(csHlsl, "main", "cs_5_0");
        D3D12_ROOT_PARAMETER params[3] = {};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.ShaderRegister = 0;
        params[0].Constants.Num32BitValues = 4;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        params[1].Descriptor.ShaderRegister = 0;
        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        params[2].Descriptor.ShaderRegister = 0;
        D3D12_ROOT_SIGNATURE_DESC rsd = {};
        rsd.NumParameters = 3;
        rsd.pParameters = params;
        ID3DBlob *rsBlob = nullptr, *rsErr = nullptr;
        HRESULT hrRs = D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr);
        ID3D12RootSignature *rs = nullptr;
        if (SUCCEEDED(hrRs) && rsBlob) {
            hrRs = dev->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
                                            __uuidof(ID3D12RootSignature), (void **)&rs);
        }
        ID3D12PipelineState *pso = nullptr;
        HRESULT hrPso = E_FAIL;
        if (csBlob && rs) {
            D3D12_COMPUTE_PIPELINE_STATE_DESC cpd = {};
            cpd.pRootSignature = rs;
            cpd.CS = { csBlob->GetBufferPointer(), csBlob->GetBufferSize() };
            hrPso = dev->CreateComputePipelineState(&cpd, __uuidof(ID3D12PipelineState), (void **)&pso);
        }
        const UINT N = 1024;
        const UINT64 bytes = N * sizeof(uint32_t);
        ID3D12Resource *inUp = nullptr, *inBuf = nullptr, *outBuf = nullptr, *outRb = nullptr;
        createBuffer(dev, D3D12_HEAP_TYPE_UPLOAD, bytes, D3D12_RESOURCE_STATE_GENERIC_READ, &inUp);
        createBufferWithFlags(dev, D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, &inBuf);
        createBufferWithFlags(dev, D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &outBuf);
        createBuffer(dev, D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST, &outRb);

        UINT bad = N;
        uint32_t sample0 = 0, sample511 = 0;
        if (pso && inUp && inBuf && outBuf && outRb) {
            uint32_t *pIn = nullptr;
            inUp->Map(0, nullptr, (void **)&pIn);
            for (UINT i = 0; i < N; ++i) pIn[i] = i * 3u + 7u;
            inUp->Unmap(0, nullptr);

            alloc->Reset();
            cl->Reset(alloc, pso);
            cl->CopyBufferRegion(inBuf, 0, inUp, 0, bytes);
            D3D12_RESOURCE_BARRIER b1 = {};
            b1.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b1.Transition.pResource = inBuf;
            b1.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
            b1.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            b1.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            cl->ResourceBarrier(1, &b1);

            cl->SetComputeRootSignature(rs);
            cl->SetPipelineState(pso);
            uint32_t consts[4] = { 13u, 1000u, N, 0u };
            cl->SetComputeRoot32BitConstants(0, 4, consts, 0);
            cl->SetComputeRootShaderResourceView(1, inBuf->GetGPUVirtualAddress());
            cl->SetComputeRootUnorderedAccessView(2, outBuf->GetGPUVirtualAddress());
            cl->Dispatch(N / 64, 1, 1);

            D3D12_RESOURCE_BARRIER b2 = {};
            b2.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b2.Transition.pResource = outBuf;
            b2.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            b2.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            b2.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            cl->ResourceBarrier(1, &b2);
            cl->CopyBufferRegion(outRb, 0, outBuf, 0, bytes);
            cl->Close();
            flushAndWait(qDirect);

            const uint32_t *pOut = nullptr;
            D3D12_RANGE rr = { 0, (SIZE_T)bytes };
            if (SUCCEEDED(outRb->Map(0, &rr, (void **)&pOut)) && pOut) {
                bad = 0;
                sample0 = pOut[0];
                sample511 = pOut[511];
                for (UINT i = 0; i < N; ++i) {
                    uint32_t exp = (i * 3u + 7u) * 13u + 1000u + (i ^ 0x5Au);
                    if (pOut[i] != exp) ++bad;
                }
                D3D12_RANGE ww = { 0, 0 };
                outRb->Unmap(0, &ww);
            }
        }
        std::snprintf(msg, sizeof msg, "rs=0x%lx pso=0x%lx bad=%u/%u out[0]=%u out[511]=%u",
                      (unsigned long)hrRs, (unsigned long)hrPso, bad, N, sample0, sample511);
        report(bad == 0, "DX12 Compute Shader (cs_5_0) Dispatch", msg);
        if (outRb) outRb->Release();
        if (outBuf) outBuf->Release();
        if (inBuf) inBuf->Release();
        if (inUp) inUp->Release();
        if (pso) pso->Release();
        if (rs) rs->Release();
        if (rsBlob) rsBlob->Release();
        if (rsErr) rsErr->Release();
        if (csBlob) csBlob->Release();
    }

    // 7. Real Hardware DX12 Graphics (vs_5_0 + ps_5_0): VB + CBV + DrawInstanced Triangle
    if (qDirect && alloc && cl && fence) {
        const char *vsHlsl = R"(
            struct VSIn { float2 pos : POSITION; float4 col : COLOR; };
            struct VSOut { float4 pos : SV_Position; float4 col : COLOR; };
            VSOut main(VSIn v) {
                VSOut o;
                o.pos = float4(v.pos, 0.0, 1.0);
                o.col = v.col;
                return o;
            }
        )";
        const char *psHlsl = R"(
            cbuffer Tint : register(b0) { float4 tint; };
            struct PSIn { float4 pos : SV_Position; float4 col : COLOR; };
            float4 main(PSIn i) : SV_Target { return i.col * tint; }
        )";
        ID3DBlob *vsBlob = compileHlsl(vsHlsl, "main", "vs_5_0");
        ID3DBlob *psBlob = compileHlsl(psHlsl, "main", "ps_5_0");
        D3D12_ROOT_PARAMETER param = {};
        param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        param.Descriptor.ShaderRegister = 0;
        param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC rsd = {};
        rsd.NumParameters = 1;
        rsd.pParameters = &param;
        rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
        ID3DBlob *rsBlob = nullptr, *rsErr = nullptr;
        HRESULT hrRs = D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr);
        ID3D12RootSignature *rs = nullptr;
        if (SUCCEEDED(hrRs) && rsBlob) {
            hrRs = dev->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
                                            __uuidof(ID3D12RootSignature), (void **)&rs);
        }
        D3D12_INPUT_ELEMENT_DESC elems[2] = {
            { "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT,       0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
            { "COLOR",    0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 8, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        };
        D3D12_GRAPHICS_PIPELINE_STATE_DESC gpd = {};
        gpd.pRootSignature = rs;
        if (vsBlob) gpd.VS = { vsBlob->GetBufferPointer(), vsBlob->GetBufferSize() };
        if (psBlob) gpd.PS = { psBlob->GetBufferPointer(), psBlob->GetBufferSize() };
        gpd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        gpd.SampleMask = UINT_MAX;
        gpd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        gpd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        gpd.RasterizerState.DepthClipEnable = TRUE;
        gpd.InputLayout = { elems, 2 };
        gpd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        gpd.NumRenderTargets = 1;
        gpd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        gpd.SampleDesc.Count = 1;
        ID3D12PipelineState *pso = nullptr;
        HRESULT hrPso = (vsBlob && psBlob && rs)
            ? dev->CreateGraphicsPipelineState(&gpd, __uuidof(ID3D12PipelineState), (void **)&pso) : E_FAIL;

        struct Vtx { float x, y, r, g, b, a; };
        const Vtx verts[3] = {
            {  0.0f,  0.8f, 1.0f, 0.5f, 0.25f, 1.0f },
            {  0.8f, -0.8f, 1.0f, 0.5f, 0.25f, 1.0f },
            { -0.8f, -0.8f, 1.0f, 0.5f, 0.25f, 1.0f },
        };
        ID3D12Resource *vb = nullptr, *cb = nullptr, *rt = nullptr, *rbTex = nullptr;
        ID3D12DescriptorHeap *rtvHeap = nullptr;
        createBuffer(dev, D3D12_HEAP_TYPE_UPLOAD, sizeof(verts), D3D12_RESOURCE_STATE_GENERIC_READ, &vb);
        createBuffer(dev, D3D12_HEAP_TYPE_UPLOAD, 256, D3D12_RESOURCE_STATE_GENERIC_READ, &cb);
        D3D12_HEAP_PROPERTIES hpDef = {}; hpDef.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC td = {};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = 64; td.Height = 64; td.DepthOrArraySize = 1; td.MipLevels = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        dev->CreateCommittedResource(&hpDef, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                     nullptr, __uuidof(ID3D12Resource), (void **)&rt);
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {}; UINT nr = 0; UINT64 rsz = 0, tot = 0;
        dev->GetCopyableFootprints(&td, 0, 1, 0, &fp, &nr, &rsz, &tot);
        createBuffer(dev, D3D12_HEAP_TYPE_READBACK, tot, D3D12_RESOURCE_STATE_COPY_DEST, &rbTex);
        D3D12_DESCRIPTOR_HEAP_DESC hd = {}; hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; hd.NumDescriptors = 1;
        dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&rtvHeap);

        uint8_t center[4] = {}, corner[4] = {};
        bool triOk = false;
        if (pso && vb && cb && rt && rbTex && rtvHeap) {
            void *p = nullptr;
            vb->Map(0, nullptr, &p); std::memcpy(p, verts, sizeof(verts)); vb->Unmap(0, nullptr);
            float tint[4] = { 0.5f, 1.0f, 1.0f, 1.0f }; // -> (0.5, 0.5, 0.25, 1.0) = (128, 128, 64, 255)
            cb->Map(0, nullptr, &p); std::memcpy(p, tint, sizeof(tint)); cb->Unmap(0, nullptr);
            D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
            dev->CreateRenderTargetView(rt, nullptr, rtv);

            alloc->Reset();
            cl->Reset(alloc, pso);
            const float bg[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
            cl->ClearRenderTargetView(rtv, bg, 0, nullptr);
            D3D12_VIEWPORT vp = { 0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 1.0f };
            D3D12_RECT sc = { 0, 0, 64, 64 };
            cl->RSSetViewports(1, &vp);
            cl->RSSetScissorRects(1, &sc);
            cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
            cl->SetGraphicsRootSignature(rs);
            cl->SetPipelineState(pso);
            cl->SetGraphicsRootConstantBufferView(0, cb->GetGPUVirtualAddress());
            cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            D3D12_VERTEX_BUFFER_VIEW vbv = { vb->GetGPUVirtualAddress(), sizeof(verts), sizeof(Vtx) };
            cl->IASetVertexBuffers(0, 1, &vbv);
            cl->DrawInstanced(3, 1, 0, 0);

            D3D12_RESOURCE_BARRIER b = {};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = rt;
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            cl->ResourceBarrier(1, &b);
            D3D12_TEXTURE_COPY_LOCATION dloc = {}, sloc = {};
            dloc.pResource = rbTex; dloc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; dloc.PlacedFootprint = fp;
            sloc.pResource = rt; sloc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; sloc.SubresourceIndex = 0;
            cl->CopyTextureRegion(&dloc, 0, 0, 0, &sloc, nullptr);
            cl->Close();
            flushAndWait(qDirect);

            const uint8_t *rp = nullptr;
            D3D12_RANGE rr = { 0, (SIZE_T)tot };
            if (SUCCEEDED(rbTex->Map(0, &rr, (void **)&rp)) && rp) {
                std::memcpy(center, rp + 32 * fp.Footprint.RowPitch + 32 * 4, 4);
                std::memcpy(corner, rp + 2 * fp.Footprint.RowPitch + 2 * 4, 4);
                triOk = (std::abs((int)center[0] - 128) <= 2 && std::abs((int)center[1] - 128) <= 2 &&
                         std::abs((int)center[2] - 64) <= 2 && center[3] == 255 &&
                         corner[0] == 0 && corner[1] == 0 && corner[2] == 0 && corner[3] == 255);
                D3D12_RANGE ww = { 0, 0 };
                rbTex->Unmap(0, &ww);
            }
        }
        std::snprintf(msg, sizeof msg, "pso=0x%lx center=(%u,%u,%u,%u) corner=(%u,%u,%u,%u)",
                      (unsigned long)hrPso, center[0], center[1], center[2], center[3],
                      corner[0], corner[1], corner[2], corner[3]);
        report(triOk, "DX12 Graphics DrawInstanced (VB+CBV)", msg);
        if (rtvHeap) rtvHeap->Release();
        if (rbTex) rbTex->Release();
        if (rt) rt->Release();
        if (cb) cb->Release();
        if (vb) vb->Release();
        if (pso) pso->Release();
        if (rs) rs->Release();
        if (rsBlob) rsBlob->Release();
        if (rsErr) rsErr->Release();
        if (vsBlob) vsBlob->Release();
        if (psBlob) psBlob->Release();
    }

    // 8. Real Hardware DX12 Graphics: DrawIndexedInstanced + Texture2D SRV Descriptor Table
    if (qDirect && alloc && cl && fence) {
        const char *vsHlsl = R"(
            struct VSIn { float2 pos : POSITION; float2 uv : TEXCOORD; };
            struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD; };
            VSOut main(VSIn v) {
                VSOut o;
                o.pos = float4(v.pos, 0.0, 1.0);
                o.uv = v.uv;
                return o;
            }
        )";
        const char *psHlsl = R"(
            Texture2D Tex0 : register(t0);
            SamplerState Samp0 : register(s0);
            struct PSIn { float4 pos : SV_Position; float2 uv : TEXCOORD; };
            float4 main(PSIn i) : SV_Target { return Tex0.Sample(Samp0, i.uv); }
        )";
        ID3DBlob *vsBlob = compileHlsl(vsHlsl, "main", "vs_5_0");
        ID3DBlob *psBlob = compileHlsl(psHlsl, "main", "ps_5_0");
        D3D12_DESCRIPTOR_RANGE rng = {};
        rng.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        rng.NumDescriptors = 1;
        rng.BaseShaderRegister = 0;
        rng.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
        D3D12_ROOT_PARAMETER param = {};
        param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        param.DescriptorTable.NumDescriptorRanges = 1;
        param.DescriptorTable.pDescriptorRanges = &rng;
        param.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_STATIC_SAMPLER_DESC ss = {};
        ss.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
        ss.AddressU = ss.AddressV = ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        ss.ShaderRegister = 0;
        ss.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_ROOT_SIGNATURE_DESC rsd = {};
        rsd.NumParameters = 1;
        rsd.pParameters = &param;
        rsd.NumStaticSamplers = 1;
        rsd.pStaticSamplers = &ss;
        rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
        ID3DBlob *rsBlob = nullptr, *rsErr = nullptr;
        HRESULT hrRs = D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr);
        ID3D12RootSignature *rs = nullptr;
        if (SUCCEEDED(hrRs) && rsBlob) {
            dev->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
                                     __uuidof(ID3D12RootSignature), (void **)&rs);
        }
        D3D12_INPUT_ELEMENT_DESC elems[2] = {
            { "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
            { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        };
        D3D12_GRAPHICS_PIPELINE_STATE_DESC gpd = {};
        gpd.pRootSignature = rs;
        if (vsBlob) gpd.VS = { vsBlob->GetBufferPointer(), vsBlob->GetBufferSize() };
        if (psBlob) gpd.PS = { psBlob->GetBufferPointer(), psBlob->GetBufferSize() };
        gpd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        gpd.SampleMask = UINT_MAX;
        gpd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        gpd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        gpd.InputLayout = { elems, 2 };
        gpd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        gpd.NumRenderTargets = 1;
        gpd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        gpd.SampleDesc.Count = 1;
        ID3D12PipelineState *pso = nullptr;
        HRESULT hrPso = (vsBlob && psBlob && rs)
            ? dev->CreateGraphicsPipelineState(&gpd, __uuidof(ID3D12PipelineState), (void **)&pso) : E_FAIL;

        struct VtxUV { float x, y, u, v; };
        const VtxUV quad[4] = {
            { -1.0f,  1.0f, 0.0f, 0.0f },
            {  1.0f,  1.0f, 1.0f, 0.0f },
            {  1.0f, -1.0f, 1.0f, 1.0f },
            { -1.0f, -1.0f, 0.0f, 1.0f },
        };
        const uint16_t idx[6] = { 0, 1, 2, 0, 2, 3 };
        ID3D12Resource *vb = nullptr, *ib = nullptr, *texUp = nullptr, *tex = nullptr, *rt = nullptr, *rbTex = nullptr;
        ID3D12DescriptorHeap *rtvHeap = nullptr, *srvHeap = nullptr;
        createBuffer(dev, D3D12_HEAP_TYPE_UPLOAD, sizeof(quad), D3D12_RESOURCE_STATE_GENERIC_READ, &vb);
        createBuffer(dev, D3D12_HEAP_TYPE_UPLOAD, sizeof(idx), D3D12_RESOURCE_STATE_GENERIC_READ, &ib);

        D3D12_HEAP_PROPERTIES hpDef = {}; hpDef.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC srcTd = {};
        srcTd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        srcTd.Width = 2; srcTd.Height = 2; srcTd.DepthOrArraySize = 1; srcTd.MipLevels = 1;
        srcTd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; srcTd.SampleDesc.Count = 1;
        dev->CreateCommittedResource(&hpDef, D3D12_HEAP_FLAG_NONE, &srcTd, D3D12_RESOURCE_STATE_COPY_DEST,
                                     nullptr, __uuidof(ID3D12Resource), (void **)&tex);
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT srcFp = {}; UINT snr = 0; UINT64 srsz = 0, stot = 0;
        dev->GetCopyableFootprints(&srcTd, 0, 1, 0, &srcFp, &snr, &srsz, &stot);
        createBuffer(dev, D3D12_HEAP_TYPE_UPLOAD, stot, D3D12_RESOURCE_STATE_GENERIC_READ, &texUp);

        D3D12_RESOURCE_DESC rtTd = {};
        rtTd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rtTd.Width = 64; rtTd.Height = 64; rtTd.DepthOrArraySize = 1; rtTd.MipLevels = 1;
        rtTd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; rtTd.SampleDesc.Count = 1;
        rtTd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        dev->CreateCommittedResource(&hpDef, D3D12_HEAP_FLAG_NONE, &rtTd, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                     nullptr, __uuidof(ID3D12Resource), (void **)&rt);
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT rtFp = {}; UINT rnr = 0; UINT64 rrsz = 0, rtot = 0;
        dev->GetCopyableFootprints(&rtTd, 0, 1, 0, &rtFp, &rnr, &rrsz, &rtot);
        createBuffer(dev, D3D12_HEAP_TYPE_READBACK, rtot, D3D12_RESOURCE_STATE_COPY_DEST, &rbTex);

        D3D12_DESCRIPTOR_HEAP_DESC hd = {}; hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; hd.NumDescriptors = 1;
        dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&rtvHeap);
        D3D12_DESCRIPTOR_HEAP_DESC shd = {};
        shd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; shd.NumDescriptors = 1;
        shd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        dev->CreateDescriptorHeap(&shd, __uuidof(ID3D12DescriptorHeap), (void **)&srvHeap);

        uint8_t tl[4] = {}, tr[4] = {}, bl[4] = {}, br[4] = {};
        bool quadOk = false;
        if (pso && vb && ib && texUp && tex && rt && rbTex && rtvHeap && srvHeap) {
            void *p = nullptr;
            vb->Map(0, nullptr, &p); std::memcpy(p, quad, sizeof(quad)); vb->Unmap(0, nullptr);
            ib->Map(0, nullptr, &p); std::memcpy(p, idx, sizeof(idx)); ib->Unmap(0, nullptr);
            uint8_t *tp = nullptr;
            texUp->Map(0, nullptr, (void **)&tp);
            std::memset(tp, 0, (size_t)stot);
            // 2x2 RGBA8: TL=Red, TR=Green, BL=Blue, BR=Yellow
            const uint8_t cTL[4] = { 255, 0, 0, 255 }, cTR[4] = { 0, 255, 0, 255 };
            const uint8_t cBL[4] = { 0, 0, 255, 255 }, cBR[4] = { 255, 255, 0, 255 };
            std::memcpy(tp + 0, cTL, 4);
            std::memcpy(tp + 4, cTR, 4);
            std::memcpy(tp + srcFp.Footprint.RowPitch + 0, cBL, 4);
            std::memcpy(tp + srcFp.Footprint.RowPitch + 4, cBR, 4);
            texUp->Unmap(0, nullptr);

            D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
            dev->CreateRenderTargetView(rt, nullptr, rtv);
            D3D12_SHADER_RESOURCE_VIEW_DESC svd = {};
            svd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            svd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            svd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            svd.Texture2D.MipLevels = 1;
            dev->CreateShaderResourceView(tex, &svd, srvHeap->GetCPUDescriptorHandleForHeapStart());

            alloc->Reset();
            cl->Reset(alloc, pso);
            D3D12_TEXTURE_COPY_LOCATION tdLoc = {}, tsLoc = {};
            tdLoc.pResource = tex; tdLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; tdLoc.SubresourceIndex = 0;
            tsLoc.pResource = texUp; tsLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; tsLoc.PlacedFootprint = srcFp;
            cl->CopyTextureRegion(&tdLoc, 0, 0, 0, &tsLoc, nullptr);
            D3D12_RESOURCE_BARRIER tb = {};
            tb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            tb.Transition.pResource = tex;
            tb.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
            tb.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
            tb.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            cl->ResourceBarrier(1, &tb);

            D3D12_VIEWPORT vp = { 0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 1.0f };
            D3D12_RECT sc = { 0, 0, 64, 64 };
            cl->RSSetViewports(1, &vp);
            cl->RSSetScissorRects(1, &sc);
            cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
            ID3D12DescriptorHeap *heaps[] = { srvHeap };
            cl->SetDescriptorHeaps(1, heaps);
            cl->SetGraphicsRootSignature(rs);
            cl->SetPipelineState(pso);
            cl->SetGraphicsRootDescriptorTable(0, srvHeap->GetGPUDescriptorHandleForHeapStart());
            cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            D3D12_VERTEX_BUFFER_VIEW vbv = { vb->GetGPUVirtualAddress(), sizeof(quad), sizeof(VtxUV) };
            D3D12_INDEX_BUFFER_VIEW ibv = { ib->GetGPUVirtualAddress(), sizeof(idx), DXGI_FORMAT_R16_UINT };
            cl->IASetVertexBuffers(0, 1, &vbv);
            cl->IASetIndexBuffer(&ibv);
            cl->DrawIndexedInstanced(6, 1, 0, 0, 0);

            D3D12_RESOURCE_BARRIER rb2 = {};
            rb2.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            rb2.Transition.pResource = rt;
            rb2.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
            rb2.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            rb2.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            cl->ResourceBarrier(1, &rb2);
            D3D12_TEXTURE_COPY_LOCATION dloc = {}, sloc = {};
            dloc.pResource = rbTex; dloc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; dloc.PlacedFootprint = rtFp;
            sloc.pResource = rt; sloc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; sloc.SubresourceIndex = 0;
            cl->CopyTextureRegion(&dloc, 0, 0, 0, &sloc, nullptr);
            cl->Close();
            flushAndWait(qDirect);

            const uint8_t *rp = nullptr;
            D3D12_RANGE rr = { 0, (SIZE_T)rtot };
            if (SUCCEEDED(rbTex->Map(0, &rr, (void **)&rp)) && rp) {
                std::memcpy(tl, rp + 16 * rtFp.Footprint.RowPitch + 16 * 4, 4);
                std::memcpy(tr, rp + 16 * rtFp.Footprint.RowPitch + 48 * 4, 4);
                std::memcpy(bl, rp + 48 * rtFp.Footprint.RowPitch + 16 * 4, 4);
                std::memcpy(br, rp + 48 * rtFp.Footprint.RowPitch + 48 * 4, 4);
                quadOk = (tl[0] == 255 && tl[1] == 0 && tl[2] == 0 &&
                          tr[0] == 0 && tr[1] == 255 && tr[2] == 0 &&
                          bl[0] == 0 && bl[1] == 0 && bl[2] == 255 &&
                          br[0] == 255 && br[1] == 255 && br[2] == 0);
                D3D12_RANGE ww = { 0, 0 };
                rbTex->Unmap(0, &ww);
            }
        }
        std::snprintf(msg, sizeof msg, "pso=0x%lx TL=(%u,%u,%u) TR=(%u,%u,%u) BL=(%u,%u,%u) BR=(%u,%u,%u)",
                      (unsigned long)hrPso, tl[0], tl[1], tl[2], tr[0], tr[1], tr[2],
                      bl[0], bl[1], bl[2], br[0], br[1], br[2]);
        report(quadOk, "DX12 DrawIndexedInstanced + Tex2D SRV", msg);
        if (srvHeap) srvHeap->Release();
        if (rtvHeap) rtvHeap->Release();
        if (rbTex) rbTex->Release();
        if (rt) rt->Release();
        if (tex) tex->Release();
        if (texUp) texUp->Release();
        if (ib) ib->Release();
        if (vb) vb->Release();
        if (pso) pso->Release();
        if (rs) rs->Release();
        if (rsBlob) rsBlob->Release();
        if (rsErr) rsErr->Release();
        if (vsBlob) vsBlob->Release();
        if (psBlob) psBlob->Release();
    }

    // 9. DX12 DSV Depth Occlusion + Alpha Blend + MRT (2 RTVs) + Batched Draws
    if (qDirect && alloc && cl && fence) {
        const char *vsHlsl = R"(
            struct VSIn { float3 pos : POSITION; float4 col : COLOR; };
            struct VSOut { float4 pos : SV_Position; float4 col : COLOR; };
            VSOut main(VSIn v) {
                VSOut o;
                o.pos = float4(v.pos, 1.0);
                o.col = v.col;
                return o;
            }
        )";
        const char *psHlsl = R"(
            struct PSIn { float4 pos : SV_Position; float4 col : COLOR; };
            struct PSOut { float4 rt0 : SV_Target0; float4 rt1 : SV_Target1; };
            PSOut main(PSIn i) {
                PSOut o;
                o.rt0 = i.col;
                o.rt1 = float4(i.col.b, i.col.g, i.col.r, 1.0);
                return o;
            }
        )";
        ID3DBlob *vsBlob = compileHlsl(vsHlsl, "main", "vs_5_0");
        ID3DBlob *psBlob = compileHlsl(psHlsl, "main", "ps_5_0");
        D3D12_ROOT_SIGNATURE_DESC rsd = {};
        rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
        ID3DBlob *rsBlob = nullptr, *rsErr = nullptr;
        D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr);
        ID3D12RootSignature *rs = nullptr;
        if (rsBlob) dev->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
                                             __uuidof(ID3D12RootSignature), (void **)&rs);
        D3D12_INPUT_ELEMENT_DESC elems[2] = {
            { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT,    0, 0,  D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
            { "COLOR",    0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        };
        D3D12_GRAPHICS_PIPELINE_STATE_DESC gpd = {};
        gpd.pRootSignature = rs;
        if (vsBlob) gpd.VS = { vsBlob->GetBufferPointer(), vsBlob->GetBufferSize() };
        if (psBlob) gpd.PS = { psBlob->GetBufferPointer(), psBlob->GetBufferSize() };
        gpd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        gpd.BlendState.RenderTarget[1].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        gpd.SampleMask = UINT_MAX;
        gpd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        gpd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        gpd.RasterizerState.DepthClipEnable = TRUE;
        gpd.DepthStencilState.DepthEnable = TRUE;
        gpd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        gpd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
        gpd.InputLayout = { elems, 2 };
        gpd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        gpd.NumRenderTargets = 2;
        gpd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        gpd.RTVFormats[1] = DXGI_FORMAT_R8G8B8A8_UNORM;
        gpd.DSVFormat = DXGI_FORMAT_D32_FLOAT;
        gpd.SampleDesc.Count = 1;
        ID3D12PipelineState *psoOpaque = nullptr, *psoBlend = nullptr;
        HRESULT hrPso1 = (vsBlob && psBlob && rs)
            ? dev->CreateGraphicsPipelineState(&gpd, __uuidof(ID3D12PipelineState), (void **)&psoOpaque) : E_FAIL;
        gpd.BlendState.RenderTarget[0].BlendEnable = TRUE;
        gpd.BlendState.RenderTarget[0].SrcBlend = D3D12_BLEND_SRC_ALPHA;
        gpd.BlendState.RenderTarget[0].DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
        gpd.BlendState.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
        gpd.BlendState.RenderTarget[0].SrcBlendAlpha = D3D12_BLEND_ONE;
        gpd.BlendState.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_ZERO;
        gpd.BlendState.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;
        gpd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        HRESULT hrPso2 = (vsBlob && psBlob && rs)
            ? dev->CreateGraphicsPipelineState(&gpd, __uuidof(ID3D12PipelineState), (void **)&psoBlend) : E_FAIL;

        struct Vtx3 { float x, y, z, r, g, b, a; };
        // 3 fullscreen triangles:
        // [0..2]: near green z=0.25 opaque
        // [3..5]: far red z=0.75 opaque (MUST be occluded by depth buffer!)
        // [6..8]: closer blue z=0.10 alpha=0.5 (MUST pass depth and blend 50/50 -> G=128, B=128!)
        const Vtx3 verts[9] = {
            { -1.0f, -1.0f, 0.25f, 0.0f, 1.0f, 0.0f, 1.0f },
            { -1.0f,  3.0f, 0.25f, 0.0f, 1.0f, 0.0f, 1.0f },
            {  3.0f, -1.0f, 0.25f, 0.0f, 1.0f, 0.0f, 1.0f },
            { -1.0f, -1.0f, 0.75f, 1.0f, 0.0f, 0.0f, 1.0f },
            { -1.0f,  3.0f, 0.75f, 1.0f, 0.0f, 0.0f, 1.0f },
            {  3.0f, -1.0f, 0.75f, 1.0f, 0.0f, 0.0f, 1.0f },
            { -1.0f, -1.0f, 0.10f, 0.0f, 0.0f, 1.0f, 0.5f },
            { -1.0f,  3.0f, 0.10f, 0.0f, 0.0f, 1.0f, 0.5f },
            {  3.0f, -1.0f, 0.10f, 0.0f, 0.0f, 1.0f, 0.5f },
        };
        ID3D12Resource *vb = nullptr, *rt0 = nullptr, *rt1 = nullptr, *dsv = nullptr, *rb0 = nullptr, *rb1 = nullptr;
        ID3D12DescriptorHeap *rtvHeap = nullptr, *dsvHeap = nullptr;
        createBuffer(dev, D3D12_HEAP_TYPE_UPLOAD, sizeof(verts), D3D12_RESOURCE_STATE_GENERIC_READ, &vb);
        D3D12_HEAP_PROPERTIES hpDef = {}; hpDef.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rtTd = {};
        rtTd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rtTd.Width = 64; rtTd.Height = 64; rtTd.DepthOrArraySize = 1; rtTd.MipLevels = 1;
        rtTd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; rtTd.SampleDesc.Count = 1;
        rtTd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        dev->CreateCommittedResource(&hpDef, D3D12_HEAP_FLAG_NONE, &rtTd, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                     nullptr, __uuidof(ID3D12Resource), (void **)&rt0);
        dev->CreateCommittedResource(&hpDef, D3D12_HEAP_FLAG_NONE, &rtTd, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                     nullptr, __uuidof(ID3D12Resource), (void **)&rt1);
        D3D12_RESOURCE_DESC dsTd = rtTd;
        dsTd.Format = DXGI_FORMAT_D32_FLOAT;
        dsTd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        D3D12_CLEAR_VALUE dsCv = {}; dsCv.Format = DXGI_FORMAT_D32_FLOAT; dsCv.DepthStencil.Depth = 1.0f;
        dev->CreateCommittedResource(&hpDef, D3D12_HEAP_FLAG_NONE, &dsTd, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                                     &dsCv, __uuidof(ID3D12Resource), (void **)&dsv);
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {}; UINT nr = 0; UINT64 rsz = 0, tot = 0;
        dev->GetCopyableFootprints(&rtTd, 0, 1, 0, &fp, &nr, &rsz, &tot);
        createBuffer(dev, D3D12_HEAP_TYPE_READBACK, tot, D3D12_RESOURCE_STATE_COPY_DEST, &rb0);
        createBuffer(dev, D3D12_HEAP_TYPE_READBACK, tot, D3D12_RESOURCE_STATE_COPY_DEST, &rb1);
        D3D12_DESCRIPTOR_HEAP_DESC rhd = {}; rhd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; rhd.NumDescriptors = 2;
        dev->CreateDescriptorHeap(&rhd, __uuidof(ID3D12DescriptorHeap), (void **)&rtvHeap);
        D3D12_DESCRIPTOR_HEAP_DESC dhd = {}; dhd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV; dhd.NumDescriptors = 1;
        dev->CreateDescriptorHeap(&dhd, __uuidof(ID3D12DescriptorHeap), (void **)&dsvHeap);

        uint8_t px0[4] = {}, px1[4] = {};
        bool ok = false;
        if (psoOpaque && psoBlend && vb && rt0 && rt1 && dsv && rb0 && rb1 && rtvHeap && dsvHeap) {
            void *p = nullptr;
            vb->Map(0, nullptr, &p); std::memcpy(p, verts, sizeof(verts)); vb->Unmap(0, nullptr);
            UINT rtvInc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
            D3D12_CPU_DESCRIPTOR_HANDLE rtvH[2];
            rtvH[0] = rtvHeap->GetCPUDescriptorHandleForHeapStart();
            rtvH[1] = { rtvH[0].ptr + rtvInc };
            dev->CreateRenderTargetView(rt0, nullptr, rtvH[0]);
            dev->CreateRenderTargetView(rt1, nullptr, rtvH[1]);
            D3D12_CPU_DESCRIPTOR_HANDLE dsvH = dsvHeap->GetCPUDescriptorHandleForHeapStart();
            dev->CreateDepthStencilView(dsv, nullptr, dsvH);

            alloc->Reset();
            cl->Reset(alloc, psoOpaque);
            const float bg[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
            cl->ClearRenderTargetView(rtvH[0], bg, 0, nullptr);
            cl->ClearRenderTargetView(rtvH[1], bg, 0, nullptr);
            cl->ClearDepthStencilView(dsvH, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
            D3D12_VIEWPORT vp = { 0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 1.0f };
            D3D12_RECT sc = { 0, 0, 64, 64 };
            cl->RSSetViewports(1, &vp);
            cl->RSSetScissorRects(1, &sc);
            cl->OMSetRenderTargets(2, rtvH, FALSE, &dsvH);
            cl->SetGraphicsRootSignature(rs);
            cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            D3D12_VERTEX_BUFFER_VIEW vbv = { vb->GetGPUVirtualAddress(), sizeof(verts), sizeof(Vtx3) };
            cl->IASetVertexBuffers(0, 1, &vbv);
            cl->SetPipelineState(psoOpaque);
            cl->DrawInstanced(3, 1, 0, 0); // near green z=0.25
            cl->DrawInstanced(3, 1, 3, 0); // far red z=0.75 (occluded!)
            cl->SetPipelineState(psoBlend);
            cl->DrawInstanced(3, 1, 6, 0); // closer blue z=0.10 alpha=0.5 (blends!)

            D3D12_RESOURCE_BARRIER bs[2] = {};
            bs[0].Type = bs[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            bs[0].Transition = { rt0, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE };
            bs[1].Transition = { rt1, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE };
            cl->ResourceBarrier(2, bs);
            D3D12_TEXTURE_COPY_LOCATION dloc = {}, sloc = {};
            dloc.pResource = rb0; dloc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; dloc.PlacedFootprint = fp;
            sloc.pResource = rt0; sloc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; sloc.SubresourceIndex = 0;
            cl->CopyTextureRegion(&dloc, 0, 0, 0, &sloc, nullptr);
            dloc.pResource = rb1; sloc.pResource = rt1;
            cl->CopyTextureRegion(&dloc, 0, 0, 0, &sloc, nullptr);
            cl->Close();
            flushAndWait(qDirect);

            const uint8_t *rp = nullptr;
            D3D12_RANGE rr = { 0, (SIZE_T)tot }, ww = { 0, 0 };
            if (SUCCEEDED(rb0->Map(0, &rr, (void **)&rp)) && rp) {
                std::memcpy(px0, rp + 32 * fp.Footprint.RowPitch + 32 * 4, 4);
                rb0->Unmap(0, &ww);
            }
            if (SUCCEEDED(rb1->Map(0, &rr, (void **)&rp)) && rp) {
                std::memcpy(px1, rp + 32 * fp.Footprint.RowPitch + 32 * 4, 4);
                rb1->Unmap(0, &ww);
            }
            // rt0 expected: R~0 (far red occluded!), G~128, B~128 (50% blue over green)
            // rt1 expected: R~128..255 (swapped blue!), G~128, B~0 (far red occluded!)
            ok = (px0[0] <= 4 && std::abs((int)px0[1] - 128) <= 6 && std::abs((int)px0[2] - 128) <= 6 &&
                  px1[0] >= 120 && px1[2] <= 4);
        }
        std::snprintf(msg, sizeof msg, "pso=0x%lx/0x%lx rt0=(%u,%u,%u,%u) rt1=(%u,%u,%u,%u)",
                      (unsigned long)hrPso1, (unsigned long)hrPso2,
                      px0[0], px0[1], px0[2], px0[3], px1[0], px1[1], px1[2], px1[3]);
        report(ok, "DX12 DSV Depth + Alpha Blend + MRT (2 RTs)", msg);
        if (dsvHeap) dsvHeap->Release();
        if (rtvHeap) rtvHeap->Release();
        if (rb1) rb1->Release();
        if (rb0) rb0->Release();
        if (dsv) dsv->Release();
        if (rt1) rt1->Release();
        if (rt0) rt0->Release();
        if (vb) vb->Release();
        if (psoBlend) psoBlend->Release();
        if (psoOpaque) psoOpaque->Release();
        if (rs) rs->Release();
        if (rsBlob) rsBlob->Release();
        if (rsErr) rsErr->Release();
        if (vsBlob) vsBlob->Release();
        if (psBlob) psBlob->Release();
    }

    // 10. DX12 Flip-Model SwapChain creation + Present(0, 0)
    if (qDirect && alloc && cl && fence) {
        WNDCLASSW wc = {};
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"SunxiD3D12SmokeWnd";
        RegisterClassW(&wc);
        HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"SunxiD3D12Smoke",
                                    WS_POPUP, 0, 0, 128, 128, nullptr, nullptr, wc.hInstance, nullptr);
        IDXGIFactory4 *fac = nullptr;
        IDXGISwapChain1 *sc1 = nullptr;
        HRESULT hrFac = CreateDXGIFactory1(__uuidof(IDXGIFactory4), (void **)&fac);
        HRESULT hrSc = E_FAIL, hrBuf = E_FAIL, hrPres = E_FAIL;
        if (hwnd && SUCCEEDED(hrFac) && fac) {
            DXGI_SWAP_CHAIN_DESC1 sd = {};
            sd.Width = 128; sd.Height = 128;
            sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            sd.SampleDesc.Count = 1;
            sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            sd.BufferCount = 2;
            sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
            hrSc = fac->CreateSwapChainForHwnd(qDirect, hwnd, &sd, nullptr, nullptr, &sc1);
            if (SUCCEEDED(hrSc) && sc1) {
                ID3D12Resource *bb = nullptr;
                hrBuf = sc1->GetBuffer(0, __uuidof(ID3D12Resource), (void **)&bb);
                ID3D12DescriptorHeap *rtvHeap = nullptr;
                D3D12_DESCRIPTOR_HEAP_DESC hd = {}; hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; hd.NumDescriptors = 1;
                if (SUCCEEDED(hrBuf) && bb &&
                    SUCCEEDED(dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&rtvHeap))) {
                    D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
                    dev->CreateRenderTargetView(bb, nullptr, rtv);
                    alloc->Reset();
                    cl->Reset(alloc, nullptr);
                    D3D12_RESOURCE_BARRIER b1 = {};
                    b1.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    b1.Transition.pResource = bb;
                    b1.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
                    b1.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
                    b1.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                    cl->ResourceBarrier(1, &b1);
                    const float clr[4] = { 0.1f, 0.4f, 0.8f, 1.0f };
                    cl->ClearRenderTargetView(rtv, clr, 0, nullptr);
                    D3D12_RESOURCE_BARRIER b2 = b1;
                    b2.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
                    b2.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
                    cl->ResourceBarrier(1, &b2);
                    cl->Close();
                    flushAndWait(qDirect);
                    hrPres = sc1->Present(0, 0);
                    rtvHeap->Release();
                }
                if (bb) bb->Release();
                sc1->Release();
            }
        }
        if (fac) fac->Release();
        if (hwnd) DestroyWindow(hwnd);
        std::snprintf(msg, sizeof msg, "sc=0x%08lx buf=0x%08lx pres=0x%08lx",
                      (unsigned long)hrSc, (unsigned long)hrBuf, (unsigned long)hrPres);
        report(SUCCEEDED(hrSc) && SUCCEEDED(hrBuf) && SUCCEEDED(hrPres),
               "DX12 SwapChain FLIP_DISCARD Present", msg);
    }

    if (ev) CloseHandle(ev);
    if (fence) fence->Release();
    if (cl) cl->Release();
    if (alloc) alloc->Release();
    if (rb) rb->Release();
    if (def) def->Release();
    if (up) up->Release();
    if (qCopy) qCopy->Release();
    if (qCompute) qCompute->Release();
    if (qDirect) qDirect->Release();
    dev->Release();
    adp->Release();
    std::printf("SUMMARY: %d PASS, %d FAIL\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
