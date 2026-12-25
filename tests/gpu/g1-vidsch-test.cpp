/* SPDX-License-Identifier: MIT */
/*
 * #70 Hardware Verification: WDDM native VidSch and direct submission paths
 * (D3DKMTCreateContextVirtual + D3DKMTSubmitCommand -> WddmSubmitCommandVirtual
 *  -> VidSchWorkerThread -> PowerVR KCCB + TrackHold -> D3DDDI_MONITORED_FENCE).
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <d3dcompiler.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../drivers/sunxi_gpu/gpu/sunxi_gpu_uapi.h"

/* Minimal D3DKMT escape glue (zero WDK dependency, ARM64 + x86 WOW64 safe). */
typedef uint32_t KMT_HANDLE;
typedef struct {
    KMT_HANDLE hAdapter;
    LUID AdapterLuid;
    uint32_t NumOfSources;
    int32_t bPresentMoveRegionsPreferred;
} KMT_ADAPTERINFO;
typedef struct {
    uint32_t NumAdapters;
    KMT_ADAPTERINFO *pAdapters;
} KMT_ENUMADAPTERS2;
typedef struct {
    KMT_HANDLE hAdapter;
} KMT_CLOSEADAPTER;
typedef struct {
    KMT_HANDLE hAdapter;
    KMT_HANDLE hDevice;
    uint32_t Type;
    uint32_t Flags;
    void *pPrivateDriverData;
    uint32_t PrivateDriverDataSize;
    KMT_HANDLE hContext;
} KMT_ESCAPE;

typedef int32_t (WINAPI *PFN_EnumAdapters2)(KMT_ENUMADAPTERS2 *);
typedef int32_t (WINAPI *PFN_CloseAdapter)(const KMT_CLOSEADAPTER *);
typedef int32_t (WINAPI *PFN_Escape)(const KMT_ESCAPE *);

struct KmtCtx {
    HMODULE gdi32;
    PFN_CloseAdapter pClose;
    PFN_Escape pEscape;
    KMT_HANDLE hAdapter;
};

static int32_t KmtDoEscape(const KmtCtx *k, uint32_t op, void *buf, uint32_t bytes) {
    auto *hdr = reinterpret_cast<SUNXI_GPU_ESC_HEADER *>(buf);
    hdr->magic = SUNXI_GPU_UAPI_MAGIC;
    hdr->version = SUNXI_GPU_UAPI_VERSION;
    hdr->op = op;
    hdr->status = 0;
    hdr->payload_bytes = bytes - static_cast<uint32_t>(sizeof(*hdr));
    hdr->reserved = 0;
    KMT_ESCAPE esc = {};
    esc.hAdapter = k->hAdapter;
    esc.Type = 0;
    esc.pPrivateDriverData = buf;
    esc.PrivateDriverDataSize = bytes;
    int32_t st = k->pEscape(&esc);
    if (st < 0) return st;
    return static_cast<int32_t>(hdr->status);
}

static bool KmtOpen(KmtCtx *out, SUNXI_GPU_ESC_DEV_QUERY *outQuery) {
    memset(out, 0, sizeof(*out));
    out->gdi32 = LoadLibraryA("gdi32.dll");
    if (!out->gdi32) return false;
    auto pEnum = reinterpret_cast<PFN_EnumAdapters2>(GetProcAddress(out->gdi32, "D3DKMTEnumAdapters2"));
    out->pClose = reinterpret_cast<PFN_CloseAdapter>(GetProcAddress(out->gdi32, "D3DKMTCloseAdapter"));
    out->pEscape = reinterpret_cast<PFN_Escape>(GetProcAddress(out->gdi32, "D3DKMTEscape"));
    if (!pEnum || !out->pClose || !out->pEscape) return false;

    KMT_ENUMADAPTERS2 ea = {};
    if (pEnum(&ea) < 0 || !ea.NumAdapters) return false;
    KMT_ADAPTERINFO *arr = static_cast<KMT_ADAPTERINFO *>(calloc(ea.NumAdapters, sizeof(KMT_ADAPTERINFO)));
    ea.pAdapters = arr;
    if (pEnum(&ea) < 0) { free(arr); return false; }

    bool found = false;
    for (uint32_t i = 0; i < ea.NumAdapters; ++i) {
        if (!found) {
            out->hAdapter = arr[i].hAdapter;
            SUNXI_GPU_ESC_DEV_QUERY q = {};
            if (KmtDoEscape(out, SunxiGpuEscDevQuery, &q, sizeof(q)) == 0 && q.feature_mask != 0) {
                if (outQuery) *outQuery = q;
                found = true;
                continue;
            }
        }
        KMT_CLOSEADAPTER ca = { arr[i].hAdapter };
        out->pClose(&ca);
    }
    free(arr);
    if (!found) {
        out->hAdapter = 0;
        FreeLibrary(out->gdi32);
        out->gdi32 = nullptr;
    }
    return found;
}

static void KmtClose(KmtCtx *k) {
    if (k->hAdapter && k->pClose) {
        KMT_CLOSEADAPTER ca = { k->hAdapter };
        k->pClose(&ca);
    }
    if (k->gdi32) FreeLibrary(k->gdi32);
    memset(k, 0, sizeof(*k));
}

static bool QueryVidSchStats(const KmtCtx *k, SUNXI_GPU_ESC_VIDSCH_STATS *st) {
    memset(st, 0, sizeof(*st));
    return KmtDoEscape(k, SunxiGpuEscVidSchStats, st, sizeof(*st)) == 0;
}

/* Both submission paths allocate KMD fences. With no VidSch traffic, a
 * completed_seq delta plus verified readback is evidence of direct submission,
 * not a per-process or per-engine job count. FW_TRACE needs debug privileges. */
struct SubmitSample {
    SUNXI_GPU_ESC_VIDSCH_STATS vs;
    SUNXI_GPU_ESC_FENCE_QUERY fence;
    SUNXI_GPU_ESC_RESET_INFO reset;
    bool valid;
};

static SubmitSample Sample(const KmtCtx *k) {
    SubmitSample s = {};
    s.valid = QueryVidSchStats(k, &s.vs) &&
              KmtDoEscape(k, SunxiGpuEscFenceQuery, &s.fence, sizeof(s.fence)) == 0 &&
              s.fence.signaled &&
              KmtDoEscape(k, SunxiGpuEscResetQuery, &s.reset, sizeof(s.reset)) == 0 &&
              !s.reset.device_lost;
    return s;
}

struct SubmitDelta {
    uint64_t sub[3], cmp[3], totalSub, totalCmp, fences, fails, drops, waitUs;
    bool valid, direct;

    // Never rescue partial or failed VidSch work with unrelated fence progress.
    bool Passed(uint64_t submitted, uint64_t completed, uint64_t minimum) const {
        if (!valid || fails || drops) return false;
        return direct ? fences >= minimum : submitted >= minimum && completed >= minimum;
    }

    const char *Path() const {
        if (!valid) return "invalid";
        if (totalSub || totalCmp) return "VidSch";
        return direct && fences ? "direct-inferred" : "no-submit";
    }
};

static SubmitDelta Measure(const SubmitSample &a, const SubmitSample &b, bool allowDirect) {
    SubmitDelta d = {};
    if (!a.valid || !b.valid || b.fence.completed_seq < a.fence.completed_seq ||
        b.reset.reset_count != a.reset.reset_count || b.reset.reset_failures != a.reset.reset_failures ||
        b.reset.dropped_jobs != a.reset.dropped_jobs || b.vs.queue_full_drops < a.vs.queue_full_drops ||
        b.vs.total_wait_us < a.vs.total_wait_us) return d;
    for (int i = 0; i < 3; ++i) {
        if (b.vs.submitted[i] < a.vs.submitted[i] || b.vs.completed[i] < a.vs.completed[i] ||
            b.vs.failed[i] < a.vs.failed[i]) return d;
        d.sub[i] = b.vs.submitted[i] - a.vs.submitted[i];
        d.cmp[i] = b.vs.completed[i] - a.vs.completed[i];
        d.totalSub += d.sub[i];
        d.totalCmp += d.cmp[i];
        d.fails += b.vs.failed[i] - a.vs.failed[i];
    }
    d.fences = b.fence.completed_seq - a.fence.completed_seq;
    d.drops = b.vs.queue_full_drops - a.vs.queue_full_drops;
    d.waitUs = b.vs.total_wait_us - a.vs.total_wait_us;
    d.direct = allowDirect && !d.totalSub && !d.totalCmp;
    d.valid = true;
    return d;
}

static int g_pass = 0, g_fail = 0;
static void Report(const char *name, bool ok, const char *detail) {
    if (ok) { ++g_pass; printf("PASS %s: %s\n", name, detail); }
    else    { ++g_fail; printf("FAIL %s: %s\n", name, detail); }
    fflush(stdout);
}

static bool RunD3D11Workload(int iters, bool runCompute, bool runCopy, int *outBad3d, int *outBadCs, int *outBadCopy) {
    *outBad3d = 0; *outBadCs = 0; *outBadCopy = 0;
    ID3D11Device *dev = nullptr;
    ID3D11DeviceContext *ctx = nullptr;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
                                   &fl, 1, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    if (FAILED(hr) || !dev || !ctx) {
        printf("  D3D11CreateDevice failed hr=0x%08lx\n", (unsigned long)hr);
        return false;
    }

    /* 1. 3D render target draw (Node 0 Geom+Frag) + readback */
    HMODULE hComp3d = LoadLibraryA("d3dcompiler_47.dll");
    auto pComp3d = hComp3d ? reinterpret_cast<pD3DCompile>(GetProcAddress(hComp3d, "D3DCompile")) : nullptr;
    ID3D11VertexShader *vs3d = nullptr;
    ID3D11PixelShader *ps3d = nullptr;
    ID3D11Buffer *cb3d = nullptr;
    if (pComp3d) {
        static const char *kVs3d =
            "float4 main(uint id : SV_VertexID) : SV_Position {\n"
            "  return float4((id == 1) ? 3.0 : -1.0, (id == 2) ? -3.0 : 1.0, 0.0, 1.0);\n"
            "}\n";
        static const char *kPs3d =
            "cbuffer C : register(b0) { float4 col; };\n"
            "float4 main() : SV_Target { return col; }\n";
        ID3DBlob *vb = nullptr, *pb = nullptr;
        if (SUCCEEDED(pComp3d(kVs3d, strlen(kVs3d), "vs", nullptr, nullptr, "main", "vs_5_0", 0, 0, &vb, nullptr))) {
            dev->CreateVertexShader(vb->GetBufferPointer(), vb->GetBufferSize(), nullptr, &vs3d);
            vb->Release();
        }
        if (SUCCEEDED(pComp3d(kPs3d, strlen(kPs3d), "ps", nullptr, nullptr, "main", "ps_5_0", 0, 0, &pb, nullptr))) {
            dev->CreatePixelShader(pb->GetBufferPointer(), pb->GetBufferSize(), nullptr, &ps3d);
            pb->Release();
        }
        D3D11_BUFFER_DESC cbd = {};
        cbd.ByteWidth = 16; cbd.Usage = D3D11_USAGE_DEFAULT; cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        dev->CreateBuffer(&cbd, nullptr, &cb3d);
    }

    D3D11_TEXTURE2D_DESC td = {};
    td.Width = 64; td.Height = 64; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    ID3D11Texture2D *rt = nullptr;
    ID3D11RenderTargetView *rtv = nullptr;
    dev->CreateTexture2D(&td, nullptr, &rt);
    dev->CreateRenderTargetView(rt, nullptr, &rtv);

    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D *stg = nullptr;
    dev->CreateTexture2D(&td, nullptr, &stg);

    D3D11_VIEWPORT vp3d = { 0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 1.0f };
    for (int i = 0; i < iters; ++i) {
        float col[4] = {
            ((i * 23 + 17) & 0xFF) / 255.0f,
            ((i * 41 + 53) & 0xFF) / 255.0f,
            ((i * 67 + 97) & 0xFF) / 255.0f,
            1.0f
        };
        if (vs3d && ps3d && cb3d) {
            ctx->UpdateSubresource(cb3d, 0, nullptr, col, 0, 0);
            ctx->OMSetRenderTargets(1, &rtv, nullptr);
            ctx->RSSetViewports(1, &vp3d);
            ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            ctx->IASetInputLayout(nullptr);
            ctx->VSSetShader(vs3d, nullptr, 0);
            ctx->PSSetShader(ps3d, nullptr, 0);
            ctx->PSSetConstantBuffers(0, 1, &cb3d);
            ctx->Draw(3, 0);
            ID3D11RenderTargetView *nullRtv = nullptr;
            ctx->OMSetRenderTargets(1, &nullRtv, nullptr);
        } else {
            ctx->ClearRenderTargetView(rtv, col);
        }
        ctx->CopyResource(stg, rt);
        D3D11_MAPPED_SUBRESOURCE m = {};
        if (SUCCEEDED(ctx->Map(stg, 0, D3D11_MAP_READ, 0, &m))) {
            const uint8_t *px = static_cast<const uint8_t *>(m.pData);
            const uint8_t er = static_cast<uint8_t>((i * 23 + 17) & 0xFF);
            const uint8_t eg = static_cast<uint8_t>((i * 41 + 53) & 0xFF);
            const uint8_t eb = static_cast<uint8_t>((i * 67 + 97) & 0xFF);
            if (abs((int)px[0] - (int)er) > 1 || abs((int)px[1] - (int)eg) > 1 ||
                abs((int)px[2] - (int)eb) > 1 || px[3] != 255) {
                ++(*outBad3d);
            }
            ctx->Unmap(stg, 0);
        } else {
            ++(*outBad3d);
        }
    }
    if (cb3d) cb3d->Release();
    if (ps3d) ps3d->Release();
    if (vs3d) vs3d->Release();
    if (hComp3d) FreeLibrary(hComp3d);
    if (stg) stg->Release();
    if (rtv) rtv->Release();
    if (rt) rt->Release();

    /* 2. Compute CDM dispatch + readback */
    if (runCompute) {
        HMODULE hComp = LoadLibraryA("d3dcompiler_47.dll");
        auto pCompile = hComp ? reinterpret_cast<pD3DCompile>(GetProcAddress(hComp, "D3DCompile")) : nullptr;
        const char *hlsl =
            "RWStructuredBuffer<uint> OutBuf : register(u0);\n"
            "[numthreads(64,1,1)]\n"
            "void main(uint3 tid : SV_DispatchThreadID) {\n"
            "  OutBuf[tid.x] = tid.x * 3u + 0x1357u;\n"
            "}\n";
        ID3DBlob *code = nullptr, *err = nullptr;
        if (!pCompile || FAILED(pCompile(hlsl, strlen(hlsl), "cs", nullptr, nullptr, "main", "cs_5_0", 0, 0, &code, &err))) {
            *outBadCs = 256;
            if (err) err->Release();
        } else {
            ID3D11ComputeShader *cs = nullptr;
            dev->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &cs);
            code->Release();

            D3D11_BUFFER_DESC bd = {};
            bd.ByteWidth = 256 * sizeof(uint32_t);
            bd.Usage = D3D11_USAGE_DEFAULT;
            bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
            bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
            bd.StructureByteStride = sizeof(uint32_t);
            ID3D11Buffer *uavBuf = nullptr;
            dev->CreateBuffer(&bd, nullptr, &uavBuf);

            D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
            ud.Format = DXGI_FORMAT_UNKNOWN;
            ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
            ud.Buffer.NumElements = 256;
            ID3D11UnorderedAccessView *uav = nullptr;
            dev->CreateUnorderedAccessView(uavBuf, &ud, &uav);

            bd.Usage = D3D11_USAGE_STAGING;
            bd.BindFlags = 0;
            bd.MiscFlags = 0;
            bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            ID3D11Buffer *csStg = nullptr;
            dev->CreateBuffer(&bd, nullptr, &csStg);

            for (int k = 0; k < 4; ++k) {
                ctx->CSSetShader(cs, nullptr, 0);
                ctx->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
                ctx->Dispatch(4, 1, 1);
                ID3D11UnorderedAccessView *nullUav = nullptr;
                ctx->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
                ctx->CopyResource(csStg, uavBuf);
                D3D11_MAPPED_SUBRESOURCE m = {};
                if (SUCCEEDED(ctx->Map(csStg, 0, D3D11_MAP_READ, 0, &m))) {
                    const uint32_t *p = static_cast<const uint32_t *>(m.pData);
                    for (uint32_t i = 0; i < 256; ++i) {
                        if (p[i] != i * 3u + 0x1357u) ++(*outBadCs);
                    }
                    ctx->Unmap(csStg, 0);
                } else {
                    *outBadCs += 256;
                }
            }
            if (csStg) csStg->Release();
            if (uav) uav->Release();
            if (uavBuf) uavBuf->Release();
            if (cs) cs->Release();
        }
        if (hComp) FreeLibrary(hComp);
    }

    /* 3. Buffer Copy / Transfer */
    if (runCopy) {
        uint32_t initData[1024];
        for (uint32_t i = 0; i < 1024; ++i) initData[i] = 0xA5000000u ^ (i * 0x10001u);
        D3D11_BUFFER_DESC bd = {};
        bd.ByteWidth = sizeof(initData);
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA sd = { initData, 0, 0 };
        ID3D11Buffer *srcB = nullptr, *dstB = nullptr, *stgB = nullptr;
        dev->CreateBuffer(&bd, &sd, &srcB);
        dev->CreateBuffer(&bd, nullptr, &dstB);
        bd.Usage = D3D11_USAGE_STAGING;
        bd.BindFlags = 0;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        dev->CreateBuffer(&bd, nullptr, &stgB);

        ctx->CopyResource(dstB, srcB);
        ctx->CopyResource(stgB, dstB);
        D3D11_MAPPED_SUBRESOURCE m = {};
        if (SUCCEEDED(ctx->Map(stgB, 0, D3D11_MAP_READ, 0, &m))) {
            const uint32_t *p = static_cast<const uint32_t *>(m.pData);
            for (uint32_t i = 0; i < 1024; ++i) {
                if (p[i] != initData[i]) ++(*outBadCopy);
            }
            ctx->Unmap(stgB, 0);
        } else {
            *outBadCopy = 1024;
        }
        if (stgB) stgB->Release();
        if (dstB) dstB->Release();
        if (srcB) srcB->Release();
    }

    ctx->Release();
    dev->Release();
    return true;
}

/* Minimal Vulkan dynamic loader for transfer and readback. */
typedef uint32_t VkFlags;
typedef uint32_t VkBool32;
typedef uint64_t VkDeviceSize;
typedef int32_t VkResult;
typedef void *VkInstance;
typedef void *VkPhysicalDevice;
typedef void *VkDevice;
typedef void *VkQueue;
typedef uint64_t VkBuffer;
typedef uint64_t VkDeviceMemory;
typedef uint64_t VkCommandPool;
typedef void *VkCommandBuffer;
typedef uint64_t VkFence;
typedef void (WINAPI *PFN_vkVoidFunction)(void);
typedef PFN_vkVoidFunction (WINAPI *PFN_vkGetInstanceProcAddr)(VkInstance, const char *);
typedef PFN_vkVoidFunction (WINAPI *PFN_vkGetDeviceProcAddr)(VkDevice, const char *);

static int find_icd_dll(char *out, size_t out_sz) {
    const char *reg_val = (sizeof(void *) == 4) ? "VulkanDriverNameWow" : "VulkanDriverName";
    const char *dll_name = (sizeof(void *) == 4) ? "vulkan_powervr_mesa_x86.dll" : "vulkan_powervr_mesa.dll";
    for (int idx = 0; idx < 16; ++idx) {
        char subkey[160];
        snprintf(subkey, sizeof(subkey),
                 "SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e968-e325-11ce-bfc1-08002be10318}\\%04d",
                 idx);
        HKEY k = nullptr;
        if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, subkey, 0, KEY_READ | KEY_WOW64_64KEY, &k) != ERROR_SUCCESS)
            continue;
        char json_path[512] = {};
        DWORD sz = sizeof(json_path), type = 0;
        if (RegQueryValueExA(k, reg_val, nullptr, &type, reinterpret_cast<LPBYTE>(json_path), &sz) == ERROR_SUCCESS && json_path[0]) {
            char *slash = strrchr(json_path, '\\');
            if (slash) {
                *(slash + 1) = '\0';
                snprintf(out, out_sz, "%s%s", json_path, dll_name);
                RegCloseKey(k);
                return 1;
            }
        }
        RegCloseKey(k);
    }
    return 0;
}

static bool RunVulkanTransferTest(int *outBad) {
    *outBad = 256;
    char icd_path[512] = {};
    HMODULE hVk = nullptr;
    if (find_icd_dll(icd_path, sizeof(icd_path))) {
        hVk = LoadLibraryA(icd_path);
    }
    if (!hVk) hVk = LoadLibraryA("vulkan-1.dll");
    if (!hVk) return false;
    auto gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(hVk, "vk_icdGetInstanceProcAddr"));
    if (!gipa) gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(hVk, "vkGetInstanceProcAddr"));
    if (!gipa) { FreeLibrary(hVk); return false; }

    typedef VkResult (WINAPI *PFN_CreateInst)(const void *, const void *, VkInstance *);
    typedef void (WINAPI *PFN_DestroyInst)(VkInstance, const void *);
    typedef VkResult (WINAPI *PFN_EnumPhys)(VkInstance, uint32_t *, VkPhysicalDevice *);
    typedef VkResult (WINAPI *PFN_CreateDev)(VkPhysicalDevice, const void *, const void *, VkDevice *);
    typedef void (WINAPI *PFN_DestroyDev)(VkDevice, const void *);
    typedef void (WINAPI *PFN_GetQueue)(VkDevice, uint32_t, uint32_t, VkQueue *);
    typedef VkResult (WINAPI *PFN_CreateBuf)(VkDevice, const void *, const void *, VkBuffer *);
    typedef void (WINAPI *PFN_DestroyBuf)(VkDevice, VkBuffer, const void *);
    typedef void (WINAPI *PFN_GetBufMemReq)(VkDevice, VkBuffer, void *);
    typedef void (WINAPI *PFN_GetPhysMemProps)(VkPhysicalDevice, void *);
    typedef VkResult (WINAPI *PFN_AllocMem)(VkDevice, const void *, const void *, VkDeviceMemory *);
    typedef void (WINAPI *PFN_FreeMem)(VkDevice, VkDeviceMemory, const void *);
    typedef VkResult (WINAPI *PFN_BindBufMem)(VkDevice, VkBuffer, VkDeviceMemory, VkDeviceSize);
    typedef VkResult (WINAPI *PFN_MapMem)(VkDevice, VkDeviceMemory, VkDeviceSize, VkDeviceSize, VkFlags, void **);
    typedef void (WINAPI *PFN_UnmapMem)(VkDevice, VkDeviceMemory);
    typedef VkResult (WINAPI *PFN_CreatePool)(VkDevice, const void *, const void *, VkCommandPool *);
    typedef void (WINAPI *PFN_DestroyPool)(VkDevice, VkCommandPool, const void *);
    typedef VkResult (WINAPI *PFN_AllocCmd)(VkDevice, const void *, VkCommandBuffer *);
    typedef VkResult (WINAPI *PFN_BeginCmd)(VkCommandBuffer, const void *);
    typedef VkResult (WINAPI *PFN_EndCmd)(VkCommandBuffer);
    typedef void (WINAPI *PFN_CmdFill)(VkCommandBuffer, VkBuffer, VkDeviceSize, VkDeviceSize, uint32_t);
    typedef void (WINAPI *PFN_CmdCopy)(VkCommandBuffer, VkBuffer, VkBuffer, uint32_t, const void *);
    typedef VkResult (WINAPI *PFN_CreateFence)(VkDevice, const void *, const void *, VkFence *);
    typedef void (WINAPI *PFN_DestroyFence)(VkDevice, VkFence, const void *);
    typedef VkResult (WINAPI *PFN_QueueSubmit)(VkQueue, uint32_t, const void *, VkFence);
    typedef VkResult (WINAPI *PFN_WaitFences)(VkDevice, uint32_t, const VkFence *, VkBool32, uint64_t);

    auto pCreateInst = reinterpret_cast<PFN_CreateInst>(gipa(nullptr, "vkCreateInstance"));
    if (!pCreateInst) { FreeLibrary(hVk); return false; }

    struct { int sType; const void *pNext; uint32_t flags; const void *pApp; uint32_t lc; const void *l; uint32_t ec; const void *e; } ici = { 1, nullptr, 0, nullptr, 0, nullptr, 0, nullptr };
    VkInstance inst = nullptr;
    if (pCreateInst(&ici, nullptr, &inst) != 0 || !inst) { FreeLibrary(hVk); return false; }

    auto pDestroyInst = reinterpret_cast<PFN_DestroyInst>(gipa(inst, "vkDestroyInstance"));
    auto pEnumPhys = reinterpret_cast<PFN_EnumPhys>(gipa(inst, "vkEnumeratePhysicalDevices"));
    auto pCreateDev = reinterpret_cast<PFN_CreateDev>(gipa(inst, "vkCreateDevice"));
    auto pGetPhysMemProps = reinterpret_cast<PFN_GetPhysMemProps>(gipa(inst, "vkGetPhysicalDeviceMemoryProperties"));
    auto gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(gipa(inst, "vkGetDeviceProcAddr"));

    uint32_t pcnt = 1;
    VkPhysicalDevice phys = nullptr;
    if (!pEnumPhys || pEnumPhys(inst, &pcnt, &phys) < 0 || !phys) { pDestroyInst(inst, nullptr); FreeLibrary(hVk); return false; }

    float prio = 1.0f;
    struct { int sType; const void *pNext; uint32_t flags; uint32_t qfi; uint32_t qc; const float *qp; } qci = { 2, nullptr, 0, 0, 1, &prio };
    struct { int sType; const void *pNext; uint32_t flags; uint32_t qcc; const void *qcs; uint32_t lc; const void *l; uint32_t ec; const void *e; const void *f; } dci = { 3, nullptr, 0, 1, &qci, 0, nullptr, 0, nullptr, nullptr };
    VkDevice dev = nullptr;
    if (pCreateDev(phys, &dci, nullptr, &dev) != 0 || !dev) { pDestroyInst(inst, nullptr); FreeLibrary(hVk); return false; }

    auto pDestroyDev = reinterpret_cast<PFN_DestroyDev>(gdpa(dev, "vkDestroyDevice"));
    auto pGetQueue = reinterpret_cast<PFN_GetQueue>(gdpa(dev, "vkGetDeviceQueue"));
    auto pCreateBuf = reinterpret_cast<PFN_CreateBuf>(gdpa(dev, "vkCreateBuffer"));
    auto pDestroyBuf = reinterpret_cast<PFN_DestroyBuf>(gdpa(dev, "vkDestroyBuffer"));
    auto pGetBufMemReq = reinterpret_cast<PFN_GetBufMemReq>(gdpa(dev, "vkGetBufferMemoryRequirements"));
    auto pAllocMem = reinterpret_cast<PFN_AllocMem>(gdpa(dev, "vkAllocateMemory"));
    auto pFreeMem = reinterpret_cast<PFN_FreeMem>(gdpa(dev, "vkFreeMemory"));
    auto pBindBufMem = reinterpret_cast<PFN_BindBufMem>(gdpa(dev, "vkBindBufferMemory"));
    auto pMapMem = reinterpret_cast<PFN_MapMem>(gdpa(dev, "vkMapMemory"));
    auto pUnmapMem = reinterpret_cast<PFN_UnmapMem>(gdpa(dev, "vkUnmapMemory"));
    auto pCreatePool = reinterpret_cast<PFN_CreatePool>(gdpa(dev, "vkCreateCommandPool"));
    auto pDestroyPool = reinterpret_cast<PFN_DestroyPool>(gdpa(dev, "vkDestroyCommandPool"));
    auto pAllocCmd = reinterpret_cast<PFN_AllocCmd>(gdpa(dev, "vkAllocateCommandBuffers"));
    auto pBeginCmd = reinterpret_cast<PFN_BeginCmd>(gdpa(dev, "vkBeginCommandBuffer"));
    auto pEndCmd = reinterpret_cast<PFN_EndCmd>(gdpa(dev, "vkEndCommandBuffer"));
    auto pCmdFill = reinterpret_cast<PFN_CmdFill>(gdpa(dev, "vkCmdFillBuffer"));
    auto pCmdCopy = reinterpret_cast<PFN_CmdCopy>(gdpa(dev, "vkCmdCopyBuffer"));
    auto pCreateFence = reinterpret_cast<PFN_CreateFence>(gdpa(dev, "vkCreateFence"));
    auto pDestroyFence = reinterpret_cast<PFN_DestroyFence>(gdpa(dev, "vkDestroyFence"));
    auto pQueueSubmit = reinterpret_cast<PFN_QueueSubmit>(gdpa(dev, "vkQueueSubmit"));
    auto pWaitFences = reinterpret_cast<PFN_WaitFences>(gdpa(dev, "vkWaitForFences"));

    VkQueue q = nullptr;
    pGetQueue(dev, 0, 0, &q);

    struct { int sType; const void *pNext; uint32_t flags; VkDeviceSize size; uint32_t usage; uint32_t sm; uint32_t qfc; const uint32_t *qfi; } bci = { 12, nullptr, 0, 4096, 3 /* SRC|DST */, 0, 0, nullptr };
    VkBuffer bSrc = 0, bDst = 0;
    pCreateBuf(dev, &bci, nullptr, &bSrc);
    pCreateBuf(dev, &bci, nullptr, &bDst);

    struct { VkDeviceSize size; VkDeviceSize align; uint32_t memBits; } req = {};
    pGetBufMemReq(dev, bSrc, &req);
    struct { uint32_t typeCount; struct { uint32_t flags; uint32_t heap; } types[32]; uint32_t heapCount; struct { VkDeviceSize size; uint32_t flags; } heaps[16]; } mp = {};
    pGetPhysMemProps(phys, &mp);
    uint32_t memIdx = 0;
    for (uint32_t i = 0; i < mp.typeCount; ++i) {
        if ((req.memBits & (1u << i)) && (mp.types[i].flags & 6u) == 6u) { memIdx = i; break; }
    }

    struct { int sType; const void *pNext; VkDeviceSize size; uint32_t idx; } mai = { 5, nullptr, req.size, memIdx };
    VkDeviceMemory mSrc = 0, mDst = 0;
    pAllocMem(dev, &mai, nullptr, &mSrc);
    pAllocMem(dev, &mai, nullptr, &mDst);
    pBindBufMem(dev, bSrc, mSrc, 0);
    pBindBufMem(dev, bDst, mDst, 0);

    struct { int sType; const void *pNext; uint32_t flags; uint32_t qfi; } pci = { 39, nullptr, 0, 0 };
    VkCommandPool pool = 0;
    pCreatePool(dev, &pci, nullptr, &pool);
    struct { int sType; const void *pNext; VkCommandPool pool; uint32_t level; uint32_t count; } cbai = { 40, nullptr, pool, 0, 1 };
    VkCommandBuffer cb = nullptr;
    pAllocCmd(dev, &cbai, &cb);

    struct { int sType; const void *pNext; uint32_t flags; const void *inh; } bi = { 42, nullptr, 1, nullptr };
    pBeginCmd(cb, &bi);
    pCmdFill(cb, bSrc, 0, 1024, 0x56494453u);
    struct { VkDeviceSize srcOff; VkDeviceSize dstOff; VkDeviceSize size; } reg = { 0, 0, 1024 };
    pCmdCopy(cb, bSrc, bDst, 1, &reg);
    pEndCmd(cb);

    struct { int sType; const void *pNext; uint32_t flags; } fci = { 8, nullptr, 0 };
    VkFence fence = 0;
    pCreateFence(dev, &fci, nullptr, &fence);

    struct { int sType; const void *pNext; uint32_t wc; const void *ws; const void *wm; uint32_t cbc; const VkCommandBuffer *cbs; uint32_t sc; const void *ss; } si = { 4, nullptr, 0, nullptr, nullptr, 1, &cb, 0, nullptr };
    VkResult sr = pQueueSubmit(q, 1, &si, fence);
    VkResult wr = (sr == 0) ? pWaitFences(dev, 1, &fence, 1, 5000000000ULL) : sr;
    if (wr == 0) {
        void *ptr = nullptr;
        if (pMapMem(dev, mDst, 0, 1024, 0, &ptr) == 0 && ptr) {
            const uint32_t *u = static_cast<const uint32_t *>(ptr);
            int bad = 0;
            for (int i = 0; i < 256; ++i) if (u[i] != 0x56494453u) ++bad;
            *outBad = bad;
            pUnmapMem(dev, mDst);
        }
    }

    pDestroyFence(dev, fence, nullptr);
    pDestroyPool(dev, pool, nullptr);
    pDestroyBuf(dev, bDst, nullptr);
    pDestroyBuf(dev, bSrc, nullptr);
    pFreeMem(dev, mDst, nullptr);
    pFreeMem(dev, mSrc, nullptr);
    pDestroyDev(dev, nullptr);
    pDestroyInst(inst, nullptr);
    FreeLibrary(hVk);
    return true;
}

int main(int argc, char **argv) {
    if (argc >= 2 && strcmp(argv[1], "--stats") == 0) {
        KmtCtx kmt = {};
        SUNXI_GPU_ESC_DEV_QUERY dq = {};
        if (!KmtOpen(&kmt, &dq)) return 1;
        SUNXI_GPU_ESC_VIDSCH_STATS st = {};
        if (!QueryVidSchStats(&kmt, &st)) { KmtClose(&kmt); return 1; }
        printf("STATS worker=%u ctxs=%u sub=[%llu,%llu,%llu] cmp=[%llu,%llu,%llu] fail=[%llu,%llu,%llu] drops=%llu waitUs=%llu\n",
               st.worker_running, st.active_contexts,
               (unsigned long long)st.submitted[0], (unsigned long long)st.submitted[1], (unsigned long long)st.submitted[2],
               (unsigned long long)st.completed[0], (unsigned long long)st.completed[1], (unsigned long long)st.completed[2],
               (unsigned long long)st.failed[0], (unsigned long long)st.failed[1], (unsigned long long)st.failed[2],
               (unsigned long long)st.queue_full_drops, (unsigned long long)st.total_wait_us);
        SUNXI_GPU_ESC_STATS gs = {};
        if (KmtDoEscape(&kmt, SunxiGpuEscStats, &gs, sizeof(gs)) == 0) {
            printf("KMD_STATS in_use=[vm=%u/%u fl=%u/%u hwrt=%u/%u ctx=%u/%u] full=[%u,%u,%u,%u] fail=[%u,%u,%u,%u] fw_heap=%u/%u(pk=%u) bos=%u mem_vms=%u mem_ctxs=%u\n",
                   gs.in_use[0], gs.limit[0], gs.in_use[1], gs.limit[1], gs.in_use[2], gs.limit[2], gs.in_use[3], gs.limit[3],
                   gs.table_full[0], gs.table_full[1], gs.table_full[2], gs.table_full[3],
                   gs.alloc_failed[0], gs.alloc_failed[1], gs.alloc_failed[2], gs.alloc_failed[3],
                   gs.fw_heap_pages_used, gs.fw_heap_pages_total, gs.fw_heap_pages_peak,
                   gs.bos, gs.mem_vms, gs.mem_ctxs);
        }
        KmtClose(&kmt);
        return 0;
    }
    if (argc >= 2 && strcmp(argv[1], "--worker") == 0) {
        int b3 = 0, bc = 0, bcp = 0;
        bool ok = RunD3D11Workload(12, true, true, &b3, &bc, &bcp);
        return (ok && b3 == 0 && bc == 0 && bcp == 0) ? 0 : 1;
    }

    printf("=== Sunxi WDDM VidSch / Direct Submit Test (#70) [%s] ===\n", sizeof(void *) == 8 ? "ARM64" : "x86-WOW64");
    KmtCtx kmt = {};
    SUNXI_GPU_ESC_DEV_QUERY dq = {};
    if (!KmtOpen(&kmt, &dq)) {
        Report("VS0_DevQueryCap_And_StatsEscape", false, "KmtOpen failed");
        return 1;
    }

    SUNXI_GPU_ESC_VIDSCH_STATS s0 = {};
    bool q0 = QueryVidSchStats(&kmt, &s0);
    bool hasCap = (dq.hdr.reserved & SUNXI_GPU_DEV_CAP_VIDSCH) != 0;
    char msg[256];
    snprintf(msg, sizeof(msg), "cap=0x%08x hasVidSch=%d statsOk=%d worker=%u ctxs=%u",
             dq.hdr.reserved, hasCap ? 1 : 0, q0 ? 1 : 0, s0.worker_running, s0.active_contexts);
    Report("VS0_DevQueryCap_And_StatsEscape", hasCap && q0, msg);

    // --require-vidsch keeps the original scheduler-only acceptance criteria.
    const bool allowDirect = !(argc > 1 && strcmp(argv[1], "--require-vidsch") == 0) &&
                             (dq.hdr.reserved & SUNXI_GPU_DEV_CAP_SUBMIT_COMPLETED);
    auto finish = [&](const SubmitSample &before, const char *name, bool pixelsOk,
                      int node, uint64_t minimum, const char *detail) {
        const SubmitSample after = Sample(&kmt);
        const SubmitDelta d = Measure(before, after, allowDirect);
        const uint64_t sub = node < 0 ? d.totalSub : d.sub[node];
        const uint64_t cmp = node < 0 ? d.totalCmp : d.cmp[node];
        const bool ok = pixelsOk && d.Passed(sub, cmp, minimum) &&
                        (d.direct || after.vs.worker_running == 1);
        char line[512];
        snprintf(line, sizeof(line),
                 "%s path=%s worker=%u dSub=%llu dCmp=%llu dFail=%llu drops=%llu "
                 "dFence=%llu nCmp=(%llu,%llu,%llu) avgWaitUs=%llu",
                 detail, d.Path(), after.vs.worker_running, (unsigned long long)sub,
                 (unsigned long long)cmp, (unsigned long long)d.fails, (unsigned long long)d.drops,
                 (unsigned long long)d.fences, (unsigned long long)d.cmp[0], (unsigned long long)d.cmp[1],
                 (unsigned long long)d.cmp[2], d.totalCmp ? (unsigned long long)(d.waitUs / d.totalCmp) : 0ULL);
        Report(name, ok, line);
    };

    SubmitSample before = Sample(&kmt);
    int b3 = 0, bc = 0, bcp = 0;
    bool d1 = RunD3D11Workload(8, false, false, &b3, &bc, &bcp);
    snprintf(msg, sizeof(msg), "bad3d=%d", b3);
    finish(before, "VS1_D3D11_3D_Render", d1 && b3 == 0, 0, 8, msg);

    before = Sample(&kmt);
    bool d2 = RunD3D11Workload(1, true, false, &b3, &bc, &bcp);
    snprintf(msg, sizeof(msg), "bad3d=%d badCs=%d", b3, bc);
    finish(before, "VS2_D3D11_Compute_CDM", d2 && b3 == 0 && bc == 0, 1, 4, msg);

    before = Sample(&kmt);
    bool d3 = RunD3D11Workload(1, false, true, &b3, &bc, &bcp);
    snprintf(msg, sizeof(msg), "bad3d=%d badCopy=%d", b3, bcp);
    finish(before, "VS3_D3D11_Copy_Transfer", d3 && b3 == 0 && bcp == 0, -1, 1, msg);

    before = Sample(&kmt);
    int vkBad = 256;
    bool vkOk = RunVulkanTransferTest(&vkBad);
    snprintf(msg, sizeof(msg), "vkOk=%d bad=%d", vkOk ? 1 : 0, vkBad);
    finish(before, "VS4_Vulkan_Transfer", vkOk && vkBad == 0, -1, 1, msg);

    /* VS5: Multi-process concurrent submission */
    before = Sample(&kmt);
    char exePath[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, exePath, MAX_PATH);
    char cmdLine[MAX_PATH + 32];
    snprintf(cmdLine, sizeof(cmdLine), "\"%s\" --worker", exePath);
    PROCESS_INFORMATION pi[2] = {};
    bool spawned = true;
    for (int i = 0; i < 2; ++i) {
        STARTUPINFOA si = {};
        si.cb = sizeof(si);
        char cl[MAX_PATH + 32];
        strcpy(cl, cmdLine);
        if (!CreateProcessA(nullptr, cl, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi[i])) {
            spawned = false;
        }
    }
    bool parentOk = RunD3D11Workload(12, true, true, &b3, &bc, &bcp);
    DWORD ec[2] = { 1, 1 };
    for (int i = 0; i < 2; ++i) {
        if (pi[i].hProcess) {
            WaitForSingleObject(pi[i].hProcess, 30000);
            GetExitCodeProcess(pi[i].hProcess, &ec[i]);
            CloseHandle(pi[i].hThread);
            CloseHandle(pi[i].hProcess);
        }
    }
    snprintf(msg, sizeof(msg), "spawn=%d ec=[%lu,%lu] pBad=(%d,%d,%d)",
             spawned ? 1 : 0, (unsigned long)ec[0], (unsigned long)ec[1], b3, bc, bcp);
    finish(before, "VS5_MultiProcess_Concurrent",
           spawned && ec[0] == 0 && ec[1] == 0 && parentOk && b3 == 0 && bc == 0 && bcp == 0,
           -1, 36, msg);

    KmtClose(&kmt);
    printf("SUMMARY: %d/%d PASS, %d FAIL\n", g_pass, g_pass + g_fail, g_fail);
    return g_fail == 0 ? 0 : 1;
}
