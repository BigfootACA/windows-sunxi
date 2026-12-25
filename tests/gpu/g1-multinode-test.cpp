/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * g1-multinode-test.cpp - WDDM 6-Node Engine Topology & Deep Scheduling Verification (#77)
 * Tests Nodes 0=3D, 1=Compute, 2=Copy (real TQ3D), 3=VideoDecode, 4=VideoProcessing, 5=VideoEncode,
 * HwQueuePacketCap=8, cross-node GPU Monitored Fence sync, and op 58 SunxiGpuEscNodeStats.
 * Works on both 64-bit ARM64 and 32-bit x86 (WOW64).
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <d3d12video.h>
#include <dxgi1_4.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "../../drivers/sunxi_gpu/gpu/sunxi_gpu_uapi.h"

using Microsoft::WRL::ComPtr;

typedef UINT32 KMT_HANDLE;
typedef struct { KMT_HANDLE hAdapter; LUID AdapterLuid; UINT NumOfSources; BOOL bPresentMoveRegionsPreferred; } KMT_ADAPTERINFO;
typedef struct { ULONG NumAdapters; KMT_ADAPTERINFO *pAdapters; } KMT_ENUMADAPTERS2;
typedef struct { KMT_HANDLE hAdapter; } KMT_CLOSEADAPTER;
typedef struct { KMT_HANDLE hAdapter; KMT_HANDLE hDevice; UINT Type; UINT Flags; void *pPrivateDriverData; UINT PrivateDriverDataSize; KMT_HANDLE hContext; } KMT_ESCAPE;
typedef struct {
    union {
        KMT_HANDLE hAdapter;
        void *pAdapter;
    };
    UINT Flags;
    KMT_HANDLE hDevice;
    void *pCommandBuffer;
    UINT CommandBufferSize;
    void *pAllocationList;
    UINT AllocationListSize;
    void *pPatchLocationList;
    UINT PatchLocationListSize;
} KMT_CREATEDEVICE;
typedef struct { KMT_HANDLE hDevice; } KMT_DESTROYDEVICE;
typedef struct {
    KMT_HANDLE hDevice;
    UINT NodeOrdinal;
    UINT EngineAffinity;
    UINT Flags;
    void *pPrivateDriverData;
    UINT PrivateDriverDataSize;
    UINT ClientHint;
    KMT_HANDLE hContext;
} KMT_CREATECONTEXTVIRTUAL;
typedef struct { KMT_HANDLE hContext; } KMT_DESTROYCONTEXT;

typedef LONG (WINAPI *PFN_EnumAdapters2)(KMT_ENUMADAPTERS2 *);
typedef LONG (WINAPI *PFN_CloseAdapter)(const KMT_CLOSEADAPTER *);
typedef LONG (WINAPI *PFN_Escape)(const KMT_ESCAPE *);
typedef LONG (WINAPI *PFN_CreateDevice)(KMT_CREATEDEVICE *);
typedef LONG (WINAPI *PFN_DestroyDevice)(const KMT_DESTROYDEVICE *);
typedef LONG (WINAPI *PFN_CreateContextVirtual)(KMT_CREATECONTEXTVIRTUAL *);
typedef LONG (WINAPI *PFN_DestroyContext)(const KMT_DESTROYCONTEXT *);

struct KmtCtx {
    HMODULE gdi32 = nullptr;
    PFN_EnumAdapters2 pEnum = nullptr;
    PFN_CloseAdapter pClose = nullptr;
    PFN_Escape pEscape = nullptr;
    PFN_CreateDevice pCreateDev = nullptr;
    PFN_DestroyDevice pDestroyDev = nullptr;
    PFN_CreateContextVirtual pCreateCtxV = nullptr;
    PFN_DestroyContext pDestroyCtx = nullptr;
    KMT_HANDLE hAdapter = 0;
};

static bool KmtOpen(KmtCtx *k) {
    k->gdi32 = LoadLibraryA("gdi32.dll");
    if (!k->gdi32) return false;
    k->pEnum = (PFN_EnumAdapters2)GetProcAddress(k->gdi32, "D3DKMTEnumAdapters2");
    k->pClose = (PFN_CloseAdapter)GetProcAddress(k->gdi32, "D3DKMTCloseAdapter");
    k->pEscape = (PFN_Escape)GetProcAddress(k->gdi32, "D3DKMTEscape");
    k->pCreateDev = (PFN_CreateDevice)GetProcAddress(k->gdi32, "D3DKMTCreateDevice");
    k->pDestroyDev = (PFN_DestroyDevice)GetProcAddress(k->gdi32, "D3DKMTDestroyDevice");
    k->pCreateCtxV = (PFN_CreateContextVirtual)GetProcAddress(k->gdi32, "D3DKMTCreateContextVirtual");
    k->pDestroyCtx = (PFN_DestroyContext)GetProcAddress(k->gdi32, "D3DKMTDestroyContext");
    if (!k->pEnum || !k->pClose || !k->pEscape) return false;

    KMT_ENUMADAPTERS2 ea = {};
    if (k->pEnum(&ea) < 0 || ea.NumAdapters == 0) return false;
    KMT_ADAPTERINFO *infos = (KMT_ADAPTERINFO *)calloc(ea.NumAdapters, sizeof(*infos));
    ea.pAdapters = infos;
    if (k->pEnum(&ea) < 0) { free(infos); return false; }
    for (ULONG i = 0; i < ea.NumAdapters; ++i) {
        SUNXI_GPU_ESC_DEV_QUERY q = {};
        q.hdr.magic = SUNXI_GPU_UAPI_MAGIC;
        q.hdr.version = SUNXI_GPU_UAPI_VERSION;
        q.hdr.op = SunxiGpuEscDevQuery;
        KMT_ESCAPE esc = {};
        esc.hAdapter = infos[i].hAdapter;
        esc.pPrivateDriverData = &q;
        esc.PrivateDriverDataSize = sizeof(q);
        if (k->pEscape(&esc) == 0 && q.hdr.status == 0) {
            k->hAdapter = infos[i].hAdapter;
            for (ULONG j = 0; j < ea.NumAdapters; ++j) {
                if (j != i) { KMT_CLOSEADAPTER ca = { infos[j].hAdapter }; k->pClose(&ca); }
            }
            free(infos);
            return true;
        }
    }
    for (ULONG j = 0; j < ea.NumAdapters; ++j) { KMT_CLOSEADAPTER ca = { infos[j].hAdapter }; k->pClose(&ca); }
    free(infos);
    return false;
}

static void KmtClose(KmtCtx *k) {
    if (k->hAdapter && k->pClose) { KMT_CLOSEADAPTER ca = { k->hAdapter }; k->pClose(&ca); k->hAdapter = 0; }
}

static LONG KmtEsc(const KmtCtx *k, uint32_t op, void *buf, uint32_t sz) {
    auto *hdr = (SUNXI_GPU_ESC_HEADER *)buf;
    hdr->magic = SUNXI_GPU_UAPI_MAGIC;
    hdr->version = SUNXI_GPU_UAPI_VERSION;
    hdr->op = op;
    hdr->status = 0;
    hdr->payload_bytes = sz - static_cast<uint32_t>(sizeof(*hdr));
    KMT_ESCAPE esc = {};
    esc.hAdapter = k->hAdapter;
    esc.pPrivateDriverData = buf;
    esc.PrivateDriverDataSize = sz;
    LONG st = k->pEscape(&esc);
    if (st < 0) return st;
    return (LONG)hdr->status;
}

static bool QueryNodeStats(const KmtCtx *k, SUNXI_GPU_ESC_NODE_STATS *ns) {
    memset(ns, 0, sizeof(*ns));
    return KmtEsc(k, SunxiGpuEscNodeStats, ns, sizeof(*ns)) == 0;
}

/* Op 58 counts VidSch submissions, not direct SUBMIT escapes. On the
 * direct path check global fence progress AND the end-to-end pixels; these
 * fences cannot be attributed to individual engines or processes. */
struct NodeSample {
    SUNXI_GPU_ESC_NODE_STATS ns;
    SUNXI_GPU_ESC_FENCE_QUERY fence;
    SUNXI_GPU_ESC_RESET_INFO reset;
    uint64_t drops;
    bool valid;
};

static NodeSample Sample(const KmtCtx *k) {
    NodeSample s = {};
    SUNXI_GPU_ESC_VIDSCH_STATS vs = {};
    s.valid = QueryNodeStats(k, &s.ns) && s.ns.node_count == 6 &&
              KmtEsc(k, SunxiGpuEscVidSchStats, &vs, sizeof(vs)) == 0 &&
              KmtEsc(k, SunxiGpuEscFenceQuery, &s.fence, sizeof(s.fence)) == 0 &&
              s.fence.signaled &&
              KmtEsc(k, SunxiGpuEscResetQuery, &s.reset, sizeof(s.reset)) == 0 &&
              !s.reset.device_lost;
    s.drops = vs.queue_full_drops;
    return s;
}

struct NodeDelta {
    uint64_t cmp[3], wddm2, fences, fails, drops;
    bool valid, direct;

    bool Clean() const { return valid && !fails && !drops; }
    const char *Path() const {
        if (!valid) return "invalid";
        if (direct) return fences ? "direct-inferred" : "no-submit";
        return "VidSch";
    }
};

static NodeDelta Measure(const NodeSample &a, const NodeSample &b, bool allowDirect) {
    NodeDelta d = {};
    if (!a.valid || !b.valid || b.fence.completed_seq < a.fence.completed_seq ||
        b.reset.reset_count != a.reset.reset_count || b.reset.reset_failures != a.reset.reset_failures ||
        b.reset.dropped_jobs != a.reset.dropped_jobs || b.drops < a.drops ||
        b.ns.wddm_submits[2] < a.ns.wddm_submits[2]) return d;
    bool traffic = false;
    for (int i = 0; i < 3; ++i) {
        if (b.ns.vidsch_sub[i] < a.ns.vidsch_sub[i] || b.ns.vidsch_cmp[i] < a.ns.vidsch_cmp[i] ||
            b.ns.vidsch_fail[i] < a.ns.vidsch_fail[i]) return d;
        d.cmp[i] = b.ns.vidsch_cmp[i] - a.ns.vidsch_cmp[i];
        d.fails += b.ns.vidsch_fail[i] - a.ns.vidsch_fail[i];
        if (d.cmp[i] || b.ns.vidsch_sub[i] != a.ns.vidsch_sub[i]) traffic = true;
    }
    d.wddm2 = b.ns.wddm_submits[2] - a.ns.wddm_submits[2];
    d.fences = b.fence.completed_seq - a.fence.completed_seq;
    d.drops = b.drops - a.drops;
    // Partial VidSch activity must still satisfy the original per-node tests.
    d.direct = allowDirect && !traffic;
    d.valid = true;
    return d;
}

static const char kCsAddHlsl[] = R"(
Texture2D<float4> SrcTex : register(t0);
RWTexture2D<float4> DstTex : register(u0);
[numthreads(8, 8, 1)]
void main(uint3 dtid : SV_DispatchThreadID) {
    float4 c = SrcTex.Load(int3(dtid.xy, 0));
    DstTex[dtid.xy] = float4(c.b, c.g, c.r, 1.0);
}
)";

int main(int argc, char **argv) {
    KmtCtx kmt = {};
    if (!KmtOpen(&kmt)) {
        printf("FAIL: could not open Sunxi WDDM adapter\n");
        return 1;
    }

    if (argc > 1 && strcmp(argv[1], "--stats") == 0) {
        SUNXI_GPU_ESC_NODE_STATS ns = {};
        if (!QueryNodeStats(&kmt, &ns)) { printf("FAIL: NodeStats escape\n"); KmtClose(&kmt); return 1; }
        printf("NODE_STATS nodes=%u wddm=0x%x ddi=0x%x flags=0x%x qcap=%u\n",
               ns.node_count, ns.wddm_version, ns.ddi_version, ns.sched_flags, ns.hw_queue_packet_cap);
        printf("  wddm_sub=[%llu,%llu,%llu,%llu,%llu,%llu]\n",
               (unsigned long long)ns.wddm_submits[0], (unsigned long long)ns.wddm_submits[1],
               (unsigned long long)ns.wddm_submits[2], (unsigned long long)ns.wddm_submits[3],
               (unsigned long long)ns.wddm_submits[4], (unsigned long long)ns.wddm_submits[5]);
        printf("  vidsch_sub=[%llu,%llu,%llu] cmp=[%llu,%llu,%llu] fail=[%llu,%llu,%llu]\n",
               (unsigned long long)ns.vidsch_sub[0], (unsigned long long)ns.vidsch_sub[1], (unsigned long long)ns.vidsch_sub[2],
               (unsigned long long)ns.vidsch_cmp[0], (unsigned long long)ns.vidsch_cmp[1], (unsigned long long)ns.vidsch_cmp[2],
               (unsigned long long)ns.vidsch_fail[0], (unsigned long long)ns.vidsch_fail[1], (unsigned long long)ns.vidsch_fail[2]);
        KmtClose(&kmt);
        return 0;
    }

    int pass = 0, fail = 0;
    printf("=== g1-multinode-test (#77 WDDM 6-Node Scheduling & Deep Pipeline) [%u-bit] ===\n",
           (unsigned)(sizeof(void *) * 8));

    /* N0: Caps & 6-node topology */
    SUNXI_GPU_ESC_DEV_QUERY dq = {};
    bool dqOk = (KmtEsc(&kmt, SunxiGpuEscDevQuery, &dq, sizeof(dq)) == 0);
    SUNXI_GPU_ESC_NODE_STATS ns0 = {};
    bool nsOk = QueryNodeStats(&kmt, &ns0);
    bool n0Ok = dqOk && nsOk &&
                (dq.hdr.reserved & SUNXI_GPU_DEV_CAP_VIDSCH) &&
                (dq.hdr.reserved & SUNXI_GPU_DEV_CAP_MULTINODE_6) &&
                ns0.node_count == 6u &&
                ns0.hw_queue_packet_cap == 8u &&
                (ns0.sched_flags & SUNXI_NODE_SCHED_FLAG_HW_QUEUE_DEPTH8) &&
                (ns0.sched_flags & SUNXI_NODE_SCHED_FLAG_VSYNC_POWERSAVE);
    printf("[%s] N0_NodeCaps_And_6EngineTopology  cap=0x%08x nodes=%u wddm=0x%x qcap=%u flags=0x%x\n",
           n0Ok ? "PASS" : "FAIL", dq.hdr.reserved, ns0.node_count, ns0.wddm_version, ns0.hw_queue_packet_cap, ns0.sched_flags);
    if (n0Ok) pass++; else fail++;

    /* Create D3D11 hardware device */
    ComPtr<IDXGIFactory4> fac;
    CreateDXGIFactory1(IID_PPV_ARGS(&fac));
    ComPtr<IDXGIAdapter1> adp;
    for (UINT i = 0; fac && fac->EnumAdapters1(i, &adp) == S_OK; ++i) {
        DXGI_ADAPTER_DESC1 d = {};
        adp->GetDesc1(&d);
        if (!(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) break;
        adp.Reset();
    }
    ComPtr<ID3D11Device> d11;
    ComPtr<ID3D11DeviceContext> ctx11;
    D3D_FEATURE_LEVEL fls[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    D3D_FEATURE_LEVEL gotFl = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr11 = D3D11CreateDevice(adp.Get(), D3D_DRIVER_TYPE_UNKNOWN, NULL, 0, fls, 2, D3D11_SDK_VERSION, &d11, &gotFl, &ctx11);

    ComPtr<ID3D11ComputeShader> csSwap;
    ComPtr<ID3D11VertexShader> vsFs;
    ComPtr<ID3D11PixelShader> psSolid;
    ComPtr<ID3D11Buffer> cbColor;
    if (SUCCEEDED(hr11)) {
        ComPtr<ID3DBlob> blob;
        if (SUCCEEDED(D3DCompile(kCsAddHlsl, strlen(kCsAddHlsl), NULL, NULL, NULL, "main", "cs_5_0", 0, 0, &blob, NULL))) {
            d11->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), NULL, &csSwap);
        }
        static const char *kVsHlsl =
            "float4 main(uint id : SV_VertexID) : SV_Position {\n"
            "  float2 p = float2((id == 1) ? 3.0 : -1.0, (id == 2) ? -3.0 : 1.0);\n"
            "  return float4(p, 0.0, 1.0);\n"
            "}\n";
        static const char *kPsHlsl =
            "cbuffer C : register(b0) { float4 col; };\n"
            "float4 main() : SV_Target { return col; }\n";
        blob.Reset();
        if (SUCCEEDED(D3DCompile(kVsHlsl, strlen(kVsHlsl), NULL, NULL, NULL, "main", "vs_5_0", 0, 0, &blob, NULL))) {
            d11->CreateVertexShader(blob->GetBufferPointer(), blob->GetBufferSize(), NULL, &vsFs);
        }
        blob.Reset();
        if (SUCCEEDED(D3DCompile(kPsHlsl, strlen(kPsHlsl), NULL, NULL, NULL, "main", "ps_5_0", 0, 0, &blob, NULL))) {
            d11->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), NULL, &psSolid);
        }
        D3D11_BUFFER_DESC cbd = {};
        cbd.ByteWidth = 16;
        cbd.Usage = D3D11_USAGE_DEFAULT;
        cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        d11->CreateBuffer(&cbd, NULL, &cbColor);
    }

    /* N1 + N2 + N3: Chain Node 0 (3D Draw) -> Node 2 (CopyResource TQ3D) -> Node 1 (Compute RB swap) -> Node 2 (Copy to staging) */
    if (SUCCEEDED(hr11) && csSwap && vsFs && psSolid && cbColor) {
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = 128; td.Height = 128; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        ComPtr<ID3D11Texture2D> rtTex, cpTex, csTex, stagTex;
        d11->CreateTexture2D(&td, NULL, &rtTex);
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        d11->CreateTexture2D(&td, NULL, &cpTex);
        td.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
        d11->CreateTexture2D(&td, NULL, &csTex);
        td.Usage = D3D11_USAGE_STAGING;
        td.BindFlags = 0;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        d11->CreateTexture2D(&td, NULL, &stagTex);

        ComPtr<ID3D11RenderTargetView> rtv;
        ComPtr<ID3D11ShaderResourceView> srv;
        ComPtr<ID3D11UnorderedAccessView> uav;
        d11->CreateRenderTargetView(rtTex.Get(), NULL, &rtv);
        d11->CreateShaderResourceView(cpTex.Get(), NULL, &srv);
        d11->CreateUnorderedAccessView(csTex.Get(), NULL, &uav);

        D3D11_VIEWPORT vp = { 0.0f, 0.0f, 128.0f, 128.0f, 0.0f, 1.0f };
        auto draw3dSolid = [&](const float c[4]) {
            ID3D11RenderTargetView *rtvs[1] = { rtv.Get() };
            ID3D11Buffer *cbs[1] = { cbColor.Get() };
            ctx11->UpdateSubresource(cbColor.Get(), 0, NULL, c, 0, 0);
            ctx11->OMSetRenderTargets(1, rtvs, NULL);
            ctx11->RSSetViewports(1, &vp);
            ctx11->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            ctx11->IASetInputLayout(NULL);
            ctx11->VSSetShader(vsFs.Get(), NULL, 0);
            ctx11->PSSetShader(psSolid.Get(), NULL, 0);
            ctx11->PSSetConstantBuffers(0, 1, cbs);
            ctx11->Draw(3, 0); /* Real Node 0 3D Geometry + Fragment draw */
            ID3D11RenderTargetView *nrtv[1] = { NULL };
            ctx11->OMSetRenderTargets(1, nrtv, NULL);
        };

        const bool allowDirect = !(argc > 1 && strcmp(argv[1], "--require-vidsch") == 0) &&
                                 (dq.hdr.reserved & SUNXI_GPU_DEV_CAP_SUBMIT_COMPLETED);
        const NodeSample a = Sample(&kmt);

        float col[4] = { 0.25f, 0.50f, 0.75f, 1.0f }; /* ~(64, 128, 191, 255) */
        draw3dSolid(col);
        ctx11->CopyResource(cpTex.Get(), rtTex.Get()); /* Node 2 TQ3D copy */
        ID3D11ShaderResourceView *srvs[1] = { srv.Get() };
        ID3D11UnorderedAccessView *uavs[1] = { uav.Get() };
        ctx11->CSSetShader(csSwap.Get(), NULL, 0);
        ctx11->CSSetShaderResources(0, 1, srvs);
        ctx11->CSSetUnorderedAccessViews(0, 1, uavs, NULL);
        ctx11->Dispatch(16, 16, 1); /* Node 1 CDM compute: swaps R<->B -> ~(191, 128, 64, 255) */
        ID3D11ShaderResourceView *nsrv[1] = { NULL };
        ID3D11UnorderedAccessView *nuav[1] = { NULL };
        ctx11->CSSetShaderResources(0, 1, nsrv);
        ctx11->CSSetUnorderedAccessViews(0, 1, nuav, NULL);
        ctx11->CopyResource(stagTex.Get(), csTex.Get()); /* Node 2 TQ3D copy */

        D3D11_MAPPED_SUBRESOURCE map = {};
        int bad = 16384;
        uint8_t px[4] = {};
        if (SUCCEEDED(ctx11->Map(stagTex.Get(), 0, D3D11_MAP_READ, 0, &map))) {
            bad = 0;
            for (UINT y = 0; y < 128; ++y) {
                const uint8_t *row = (const uint8_t *)map.pData + y * map.RowPitch;
                for (UINT x = 0; x < 128; ++x) {
                    const uint8_t *p = row + x * 4;
                    if (y == 64 && x == 64) memcpy(px, p, 4);
                    if (abs((int)p[0] - 191) > 2 || abs((int)p[1] - 128) > 2 || abs((int)p[2] - 64) > 2 || p[3] < 253)
                        bad++;
                }
            }
            ctx11->Unmap(stagTex.Get(), 0);
        }
        const NodeDelta d = Measure(a, Sample(&kmt), allowDirect);
        // Draw, copy and dispatch must advance at least three fences in direct mode.
        const bool directChain = d.direct && d.fences >= 3 && bad == 0;
        bool n1Ok = d.Clean() && (directChain || (d.cmp[0] && d.cmp[1]));
        printf("[%s] N1_Node0_3D_And_Node1_Compute    path=%s dCmp0=%llu dCmp1=%llu fail=%llu drops=%llu dFence=%llu\n",
               n1Ok ? "PASS" : "FAIL", d.Path(), (unsigned long long)d.cmp[0], (unsigned long long)d.cmp[1],
               (unsigned long long)d.fails, (unsigned long long)d.drops, (unsigned long long)d.fences);
        if (n1Ok) pass++; else fail++;

        bool n2Ok = d.Clean() && (directChain || (d.cmp[2] && d.wddm2));
        printf("[%s] N2_Copy_Transfer                  path=%s dCmp2=%llu dWddm2=%llu fail=%llu dFence=%llu\n",
               n2Ok ? "PASS" : "FAIL", d.Path(), (unsigned long long)d.cmp[2], (unsigned long long)d.wddm2,
               (unsigned long long)d.fails, (unsigned long long)d.fences);
        if (n2Ok) pass++; else fail++;

        bool n3Ok = bad == 0 && n1Ok && n2Ok;
        printf("[%s] N3_CrossNode_Sync_3D_Copy_CS     path=%s px=(%u,%u,%u,%u) bad=%d/16384\n",
               n3Ok ? "PASS" : "FAIL", d.Path(), px[0], px[1], px[2], px[3], bad);
        if (n3Ok) pass++; else fail++;

        /* N5: 32 iterations of draw, copy and compute, then a single readback. */
        const NodeSample s0 = Sample(&kmt);
        for (int i = 0; i < 32; ++i) {
            float c[4] = { (float)((i * 7) & 255) / 255.0f, 0.5f, 0.25f, 1.0f };
            draw3dSolid(c);
            ctx11->CopyResource(cpTex.Get(), rtTex.Get());
            ctx11->CSSetShader(csSwap.Get(), NULL, 0);
            ctx11->CSSetShaderResources(0, 1, srvs);
            ctx11->CSSetUnorderedAccessViews(0, 1, uavs, NULL);
            ctx11->Dispatch(16, 16, 1);
            ctx11->CSSetShaderResources(0, 1, nsrv);
            ctx11->CSSetUnorderedAccessViews(0, 1, nuav, NULL);
        }
        ctx11->CopyResource(stagTex.Get(), csTex.Get());
        int badEnd = 1;
        uint8_t endPx[4] = {};
        if (SUCCEEDED(ctx11->Map(stagTex.Get(), 0, D3D11_MAP_READ, 0, &map))) {
            const uint8_t *p = (const uint8_t *)map.pData + 64 * map.RowPitch + 64 * 4;
            memcpy(endPx, p, 4);
            int expB = (31 * 7) & 255; /* swapped from R to B */
            badEnd = (abs((int)p[0] - 64) <= 2 && abs((int)p[1] - 128) <= 2 && abs((int)p[2] - expB) <= 2) ? 0 : 1;
            ctx11->Unmap(stagTex.Get(), 0);
        }
        const NodeDelta burst = Measure(s0, Sample(&kmt), allowDirect);
        bool n5Ok = badEnd == 0 && burst.Clean() &&
                    (burst.direct ? burst.fences >= 32 * 3 :
                     burst.cmp[0] >= 32 && burst.cmp[1] >= 32 && burst.cmp[2] >= 32);
        printf("[%s] N5_Burst32_Depth8_3Nodes         path=%s dCmp=(%llu,%llu,%llu) fail=%llu drops=%llu "
               "dFence=%llu endPx=(%u,%u,%u)\n",
               n5Ok ? "PASS" : "FAIL", burst.Path(), (unsigned long long)burst.cmp[0],
               (unsigned long long)burst.cmp[1], (unsigned long long)burst.cmp[2],
               (unsigned long long)burst.fails, (unsigned long long)burst.drops,
               (unsigned long long)burst.fences, endPx[0], endPx[1], endPx[2]);
        if (n5Ok) pass++; else fail++;
    } else {
        printf("[FAIL] N1..N3/N5 skipped (d3d11 hr=0x%08lx)\n", (unsigned long)hr11);
        fail += 4;
    }

    /* N4: D3D12 Dedicated Copy (Node 2), Video Decode (Node 3), Video Process (Node 4) & Node 5 Context Verification */
    {
        SUNXI_GPU_ESC_NODE_STATS v0 = {}, v1 = {};
        const bool beforeOk = QueryNodeStats(&kmt, &v0);
        ComPtr<ID3D12Device> d12;
        HRESULT hr12 = D3D12CreateDevice(adp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&d12));
        bool q2Ok = false, q3Ok = false, q4Ok = false, ctx5Ok = false;
        if (SUCCEEDED(hr12)) {
            auto runEmptyQueue = [&](D3D12_COMMAND_LIST_TYPE type) -> bool {
                D3D12_COMMAND_QUEUE_DESC qd = {};
                qd.Type = type;
                ComPtr<ID3D12CommandQueue> q;
                if (FAILED(d12->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)))) return false;
                ComPtr<ID3D12CommandAllocator> ca;
                if (FAILED(d12->CreateCommandAllocator(type, IID_PPV_ARGS(&ca)))) return false;
                ComPtr<ID3D12CommandList> cl;
                if (type == D3D12_COMMAND_LIST_TYPE_COPY) {
                    ComPtr<ID3D12GraphicsCommandList> gcl;
                    if (FAILED(d12->CreateCommandList(0, type, ca.Get(), NULL, IID_PPV_ARGS(&gcl)))) return false;
                    if (FAILED(gcl->Close())) return false;
                    cl = gcl;
                } else if (type == D3D12_COMMAND_LIST_TYPE_VIDEO_DECODE) {
                    ComPtr<ID3D12VideoDecodeCommandList> vcl;
                    if (FAILED(d12->CreateCommandList(0, type, ca.Get(), NULL, IID_PPV_ARGS(&vcl)))) return false;
                    if (FAILED(vcl->Close())) return false;
                    cl = vcl;
                } else if (type == D3D12_COMMAND_LIST_TYPE_VIDEO_PROCESS) {
                    ComPtr<ID3D12VideoProcessCommandList> vcl;
                    if (FAILED(d12->CreateCommandList(0, type, ca.Get(), NULL, IID_PPV_ARGS(&vcl)))) return false;
                    if (FAILED(vcl->Close())) return false;
                    cl = vcl;
                } else {
                    return false;
                }
                ID3D12CommandList *cls[1] = { cl.Get() };
                q->ExecuteCommandLists(1, cls);
                ComPtr<ID3D12Fence> f;
                if (FAILED(d12->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f)))) return false;
                HANDLE ev = CreateEventW(NULL, FALSE, FALSE, NULL);
                if (!ev) return false;
                const bool signaled = SUCCEEDED(f->SetEventOnCompletion(1, ev)) &&
                                      SUCCEEDED(q->Signal(f.Get(), 1)) &&
                                      WaitForSingleObject(ev, 5000) == WAIT_OBJECT_0;
                CloseHandle(ev);
                return signaled && f->GetCompletedValue() == 1;
            };
            q2Ok = runEmptyQueue(D3D12_COMMAND_LIST_TYPE_COPY);
            q3Ok = runEmptyQueue(D3D12_COMMAND_LIST_TYPE_VIDEO_DECODE);
            q4Ok = runEmptyQueue(D3D12_COMMAND_LIST_TYPE_VIDEO_PROCESS);
        }
        /* Verify Node 5 (DXGK_ENGINE_TYPE_VIDEO_ENCODE) virtual context creation via D3DKMT */
        if (kmt.pCreateDev && kmt.pDestroyDev && kmt.pCreateCtxV && kmt.pDestroyCtx) {
            KMT_CREATEDEVICE cd = {};
            cd.hAdapter = kmt.hAdapter;
            if (kmt.pCreateDev(&cd) >= 0 && cd.hDevice) {
                KMT_CREATECONTEXTVIRTUAL ccv = {};
                ccv.hDevice = cd.hDevice;
                ccv.NodeOrdinal = 5u;
                ccv.EngineAffinity = 1u;
                if (kmt.pCreateCtxV(&ccv) >= 0 && ccv.hContext) {
                    ctx5Ok = true;
                    KMT_DESTROYCONTEXT dc = { ccv.hContext };
                    kmt.pDestroyCtx(&dc);
                }
                KMT_DESTROYDEVICE dd = { cd.hDevice };
                kmt.pDestroyDev(&dd);
            }
        }
        const bool statsOk = beforeOk && QueryNodeStats(&kmt, &v1);
        auto submitted = [&](int n) -> uint64_t {
            return statsOk && v1.wddm_submits[n] > v0.wddm_submits[n] ?
                   v1.wddm_submits[n] - v0.wddm_submits[n] : 0;
        };
        uint64_t dw2 = submitted(2), dw3 = submitted(3), dw4 = submitted(4);
        bool n4Ok = q2Ok && q3Ok && q4Ok && ctx5Ok && dw2 > 0 && dw3 > 0 && dw4 > 0;
        printf("[%s] N4_D3D12_Nodes2_3_4_And_Node5Ctx  q=(%d,%d,%d) ctx5=%d dWddm=(%llu,%llu,%llu)\n",
               n4Ok ? "PASS" : "FAIL", (int)q2Ok, (int)q3Ok, (int)q4Ok, (int)ctx5Ok,
               (unsigned long long)dw2, (unsigned long long)dw3, (unsigned long long)dw4);
        if (n4Ok) pass++; else fail++;
    }

    KmtClose(&kmt);
    printf("\nSUMMARY: %d PASS, %d FAIL\n", pass, fail);
    return fail ? 1 : 0;
}
