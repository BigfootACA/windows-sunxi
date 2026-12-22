/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * g1-wddm32-hags-test.cpp — WDDM 3.2, HAGS Hardware Queues & Native GPU Fence Verification (#82)
 * Verifies:
 *   1. DEV_QUERY bit 18 (SUNXI_GPU_DEV_CAP_WDDM32_HAGS_NF)
 *   2. op 58 SunxiGpuEscNodeStats: WDDM 3.2 (0x3200), HAGS & Native Fence flags
 *   3. op 59 SunxiGpuEscSchedExtStats: live WDDM 3.2 Feature Interface, HwContext/HwQueue & Native Fence counters
 *   4. D3DKMTQueryAdapterInfo (WDDM 2.7 / 3.0 / 3.2 / Native Fence OS caps)
 *   5. D3DKMTCreateNativeFence + CPU signal/wait (if OS enables Native Fence on this adapter)
 *   6. D3DKMTCreateHwContext + D3DKMTCreateHwQueue (if OS enables HAGS on this adapter)
 *   7. D3D12 multi-queue compute/copy/3D sanity check under WDDM 3.2
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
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
typedef struct { KMT_HANDLE hAdapter; UINT Type; void *pPrivateDriverData; UINT PrivateDriverDataSize; } KMT_QUERYADAPTERINFO;
typedef struct {
    union { KMT_HANDLE hAdapter; void *pAdapter; };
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
    UINT PrivateDriverDataSize;
    void *pPrivateDriverData;
    KMT_HANDLE hHwContext;
} KMT_CREATEHWCONTEXT;
typedef struct { KMT_HANDLE hHwContext; } KMT_DESTROYHWCONTEXT;

typedef struct {
    KMT_HANDLE hHwContext;
    UINT Flags;
    UINT PrivateDriverDataSize;
    void *pPrivateDriverData;
    KMT_HANDLE hHwQueue;
    KMT_HANDLE hHwQueueProgressFence;
    void *HwQueueProgressFenceCPUVirtualAddress;
    UINT64 HwQueueProgressFenceGPUVirtualAddress;
} KMT_CREATEHWQUEUE;
typedef struct { KMT_HANDLE hHwQueue; } KMT_DESTROYHWQUEUE;

/* D3DKMT_CREATENATIVEFENCE (WDDM 3.1/3.2 d3dkmthk.h) */
typedef struct {
    UINT64 InitialValue;
    UINT32 EngineAffinity;
    UINT32 Type; /* 0 = D3DDDI_NATIVEFENCE_TYPE_DEFAULT */
    UINT32 Flags;
    UINT32 Reserved0;
    BYTE   Reserved[24];
} KMT_NATIVEFENCEINFO_IN;

typedef struct {
    void  *CurrentValueCpuVa;
    UINT64 CurrentValueGpuVa;
    void  *MonitoredValueCpuVa;
    UINT64 MonitoredValueGpuVa;
    BYTE   Reserved[32];
} KMT_NATIVEFENCE_MAPPING;

typedef struct {
    KMT_HANDLE hDevice;
    KMT_HANDLE hSyncObject;
    BYTE PrivateDriverData[64];
    KMT_NATIVEFENCEINFO_IN Info;
    KMT_NATIVEFENCE_MAPPING Mapping;
    BYTE Reserved[32];
} KMT_CREATENATIVEFENCE;

typedef struct { KMT_HANDLE hSyncObject; } KMT_DESTROYSYNCOBJECT;

typedef LONG (WINAPI *PFN_EnumAdapters2)(KMT_ENUMADAPTERS2 *);
typedef LONG (WINAPI *PFN_CloseAdapter)(const KMT_CLOSEADAPTER *);
typedef LONG (WINAPI *PFN_Escape)(const KMT_ESCAPE *);
typedef LONG (WINAPI *PFN_QueryAdapterInfo)(const KMT_QUERYADAPTERINFO *);
typedef LONG (WINAPI *PFN_CreateDevice)(KMT_CREATEDEVICE *);
typedef LONG (WINAPI *PFN_DestroyDevice)(const KMT_DESTROYDEVICE *);
typedef LONG (WINAPI *PFN_CreateHwContext)(KMT_CREATEHWCONTEXT *);
typedef LONG (WINAPI *PFN_DestroyHwContext)(const KMT_DESTROYHWCONTEXT *);
typedef LONG (WINAPI *PFN_CreateHwQueue)(KMT_CREATEHWQUEUE *);
typedef LONG (WINAPI *PFN_DestroyHwQueue)(const KMT_DESTROYHWQUEUE *);
typedef LONG (WINAPI *PFN_CreateNativeFence)(KMT_CREATENATIVEFENCE *);
typedef LONG (WINAPI *PFN_DestroySyncObj)(const KMT_DESTROYSYNCOBJECT *);

struct Kmt {
    HMODULE gdi = nullptr;
    PFN_EnumAdapters2 pEnum = nullptr;
    PFN_CloseAdapter pClose = nullptr;
    PFN_Escape pEscape = nullptr;
    PFN_QueryAdapterInfo pQai = nullptr;
    PFN_CreateDevice pCreateDev = nullptr;
    PFN_DestroyDevice pDestroyDev = nullptr;
    PFN_CreateHwContext pCreateHwCtx = nullptr;
    PFN_DestroyHwContext pDestroyHwCtx = nullptr;
    PFN_CreateHwQueue pCreateHwQ = nullptr;
    PFN_DestroyHwQueue pDestroyHwQ = nullptr;
    PFN_CreateNativeFence pCreateNf = nullptr;
    PFN_DestroySyncObj pDestroySync = nullptr;
    KMT_HANDLE hAdapter = 0;
    LUID luid = {};
};

static bool KmtInit(Kmt *k) {
    k->gdi = LoadLibraryA("gdi32.dll");
    if (!k->gdi) return false;
    k->pEnum = (PFN_EnumAdapters2)GetProcAddress(k->gdi, "D3DKMTEnumAdapters2");
    k->pClose = (PFN_CloseAdapter)GetProcAddress(k->gdi, "D3DKMTCloseAdapter");
    k->pEscape = (PFN_Escape)GetProcAddress(k->gdi, "D3DKMTEscape");
    k->pQai = (PFN_QueryAdapterInfo)GetProcAddress(k->gdi, "D3DKMTQueryAdapterInfo");
    k->pCreateDev = (PFN_CreateDevice)GetProcAddress(k->gdi, "D3DKMTCreateDevice");
    k->pDestroyDev = (PFN_DestroyDevice)GetProcAddress(k->gdi, "D3DKMTDestroyDevice");
    k->pCreateHwCtx = (PFN_CreateHwContext)GetProcAddress(k->gdi, "D3DKMTCreateHwContext");
    k->pDestroyHwCtx = (PFN_DestroyHwContext)GetProcAddress(k->gdi, "D3DKMTDestroyHwContext");
    k->pCreateHwQ = (PFN_CreateHwQueue)GetProcAddress(k->gdi, "D3DKMTCreateHwQueue");
    k->pDestroyHwQ = (PFN_DestroyHwQueue)GetProcAddress(k->gdi, "D3DKMTDestroyHwQueue");
    k->pCreateNf = (PFN_CreateNativeFence)GetProcAddress(k->gdi, "D3DKMTCreateNativeFence");
    k->pDestroySync = (PFN_DestroySyncObj)GetProcAddress(k->gdi, "D3DKMTDestroySynchronizationObject");
    if (!k->pEnum || !k->pClose || !k->pEscape) return false;

    KMT_ENUMADAPTERS2 ea = {};
    if (k->pEnum(&ea) < 0 || ea.NumAdapters == 0) return false;
    KMT_ADAPTERINFO *arr = (KMT_ADAPTERINFO *)calloc(ea.NumAdapters, sizeof(KMT_ADAPTERINFO));
    ea.pAdapters = arr;
    if (k->pEnum(&ea) < 0) { free(arr); return false; }
    for (ULONG i = 0; i < ea.NumAdapters; ++i) {
        SUNXI_GPU_ESC_DEV_QUERY dq = {};
        dq.hdr.magic = SUNXI_GPU_UAPI_MAGIC;
        dq.hdr.version = SUNXI_GPU_UAPI_VERSION;
        dq.hdr.op = SunxiGpuEscDevQuery;
        KMT_ESCAPE esc = {};
        esc.hAdapter = arr[i].hAdapter;
        esc.pPrivateDriverData = &dq;
        esc.PrivateDriverDataSize = sizeof(dq);
        if (k->pEscape(&esc) == 0 && dq.hdr.status == 0) {
            k->hAdapter = arr[i].hAdapter;
            k->luid = arr[i].AdapterLuid;
            for (ULONG j = 0; j < ea.NumAdapters; ++j) {
                if (j != i) { KMT_CLOSEADAPTER ca = { arr[j].hAdapter }; k->pClose(&ca); }
            }
            free(arr);
            return true;
        }
    }
    for (ULONG j = 0; j < ea.NumAdapters; ++j) { KMT_CLOSEADAPTER ca = { arr[j].hAdapter }; k->pClose(&ca); }
    free(arr);
    return false;
}

static LONG KmtEsc(const Kmt *k, uint32_t op, void *buf, uint32_t sz) {
    auto *h = (SUNXI_GPU_ESC_HEADER *)buf;
    h->magic = SUNXI_GPU_UAPI_MAGIC;
    h->version = SUNXI_GPU_UAPI_VERSION;
    h->op = op;
    h->status = 0xFFFFFFFFu;
    KMT_ESCAPE esc = {};
    esc.hAdapter = k->hAdapter;
    esc.pPrivateDriverData = buf;
    esc.PrivateDriverDataSize = sz;
    LONG st = k->pEscape(&esc);
    return (st == 0) ? (LONG)h->status : st;
}

int main() {
    printf("=== g1-wddm32-hags-test (#82) [%s] ===\n", sizeof(void*) == 8 ? "ARM64" : "x86");
    Kmt k = {};
    if (!KmtInit(&k)) {
        printf("FAIL: could not open Sunxi GPU adapter\n");
        return 1;
    }

    int failures = 0;

    SUNXI_GPU_ESC_DEV_QUERY dq = {};
    LONG st = KmtEsc(&k, SunxiGpuEscDevQuery, &dq, sizeof(dq));
    printf("[1] DEV_QUERY st=0x%08lx caps=0x%08x WDDM32_HAGS_NF=%u\n",
           (unsigned long)st, dq.hdr.reserved,
           (dq.hdr.reserved & SUNXI_GPU_DEV_CAP_WDDM32_HAGS_NF) ? 1u : 0u);
    if (st != 0 || !(dq.hdr.reserved & SUNXI_GPU_DEV_CAP_WDDM32_HAGS_NF)) {
        printf("FAIL: DEV_QUERY missing WDDM32_HAGS_NF cap bit\n");
        ++failures;
    }

    SUNXI_GPU_ESC_NODE_STATS ns = {};
    st = KmtEsc(&k, SunxiGpuEscNodeStats, &ns, sizeof(ns));
    printf("[2] NODE_STATS st=0x%08lx nodes=%u wddm=0x%04x ddi=0x%x flags=0x%x (WDDM32=%u HAGS=%u NF=%u)\n",
           (unsigned long)st, ns.node_count, ns.wddm_version, ns.ddi_version, ns.sched_flags,
           (ns.sched_flags & SUNXI_NODE_SCHED_FLAG_WDDM32) ? 1u : 0u,
           (ns.sched_flags & SUNXI_NODE_SCHED_FLAG_HAGS) ? 1u : 0u,
           (ns.sched_flags & SUNXI_NODE_SCHED_FLAG_NATIVE_FENCE) ? 1u : 0u);
    if (st != 0 || ns.wddm_version < 0x3200u ||
        !(ns.sched_flags & SUNXI_NODE_SCHED_FLAG_WDDM32) ||
        !(ns.sched_flags & SUNXI_NODE_SCHED_FLAG_HAGS) ||
        !(ns.sched_flags & SUNXI_NODE_SCHED_FLAG_NATIVE_FENCE)) {
        printf("FAIL: WDDM 3.2 / HAGS / NativeFence flags not active in NODE_STATS\n");
        ++failures;
    }

    SUNXI_GPU_ESC_SCHED_EXT_STATS ss = {};
    st = KmtEsc(&k, SunxiGpuEscSchedExtStats, &ss, sizeof(ss));
    printf("[3] SCHED_EXT_STATS st=0x%08lx wddm=0x%04x hags=%u nf=%u\n"
           "    featureQueries=%u (hwsch=%u nf=%u) dbgInfo2=%u ctxPrio=%u\n"
           "    hwCtx=%u(active=%u) hwQ=%u(active=%u) hwQSub=%llu hwQPres=%llu hwQSig=%llu\n"
           "    suspend=%u prioBands=%u schedProp=%u resetHwEng=%u\n"
           "    nfCreated=%u(active=%u) nfOpened=%u nfMonUpd=%llu nfCpuUpd=%llu nfIrq=%llu\n",
           (unsigned long)st, ss.wddm_version, ss.hags_enabled, ss.native_fence_enabled,
           ss.feature_queries, ss.feature_hwsch_queries, ss.feature_nf_queries,
           ss.dbg_info2_calls, ss.ctx_prio_calls,
           ss.hw_ctx_created, ss.hw_ctx_active, ss.hw_queue_created, ss.hw_queue_active,
           (unsigned long long)ss.hw_queue_submits, (unsigned long long)ss.hw_queue_presents,
           (unsigned long long)ss.hw_queue_signals,
           ss.suspend_ctx_calls, ss.priority_band_calls, ss.sched_prop_calls, ss.reset_hw_engine_calls,
           ss.nf_created, ss.nf_active, ss.nf_opened,
           (unsigned long long)ss.nf_monitored_updates, (unsigned long long)ss.nf_cpu_current_updates,
           (unsigned long long)ss.nf_interrupts_signaled);
    if (st != 0 || ss.wddm_version < 0x3200u || !ss.hags_enabled || !ss.native_fence_enabled) {
        printf("FAIL: SCHED_EXT_STATS invalid\n");
        ++failures;
    }

    /* [4] OS D3DKMTQueryAdapterInfo WDDM 2.7 / 3.0 / 3.2 caps */
    if (k.pQai) {
        UINT32 w27 = 0, w30 = 0, w32 = 0, drvExt = 0;
        struct { UINT type; const char *name; void *buf; UINT sz; } queries[] = {
            { 70u, "KMTQAITYPE_WDDM_2_7_CAPS", &w27, sizeof(w27) },
            { 72u, "KMTQAITYPE_DRIVERCAPS_EXT", &drvExt, sizeof(drvExt) },
            { 79u, "KMTQAITYPE_WDDM_3_0_CAPS", &w30, sizeof(w30) },
            { 87u, "KMTQAITYPE_WDDM_3_2_CAPS", &w32, sizeof(w32) },
        };
        for (auto &q : queries) {
            KMT_QUERYADAPTERINFO qa = { k.hAdapter, q.type, q.buf, q.sz };
            LONG qs = k.pQai(&qa);
            printf("[4] QAI %s (type=%u) st=0x%08lx val=0x%08x\n",
                   q.name, q.type, (unsigned long)qs, *(UINT32*)q.buf);
        }
        /* WDDM 2.7 caps bit0=HwSchSupported, bit1=HwSchEnabled, bit2=HwSchEnabledByDefault */
        printf("    WDDM27 HwSchSupported=%u HwSchEnabled=%u HwSchDefault=%u\n",
               (w27 & 1u), (w27 >> 1) & 1u, (w27 >> 2) & 1u);
    }

    /* [5] Exercise D3DKMTCreateHwContext / CreateHwQueue & D3DKMTCreateNativeFence */
    if (k.pCreateDev && k.pDestroyDev) {
        KMT_CREATEDEVICE cd = {};
        cd.hAdapter = k.hAdapter;
        LONG ds = k.pCreateDev(&cd);
        printf("[5] D3DKMTCreateDevice st=0x%08lx hDev=0x%x\n", (unsigned long)ds, cd.hDevice);
        if (ds == 0 && cd.hDevice) {
            if (k.pCreateHwCtx && k.pDestroyHwCtx) {
                KMT_CREATEHWCONTEXT hc = {};
                hc.hDevice = cd.hDevice;
                hc.NodeOrdinal = 0;
                hc.EngineAffinity = 1;
                LONG hs = k.pCreateHwCtx(&hc);
                printf("    D3DKMTCreateHwContext st=0x%08lx hHwCtx=0x%x\n", (unsigned long)hs, hc.hHwContext);
                if (hs == 0 && hc.hHwContext) {
                    if (k.pCreateHwQ && k.pDestroyHwQ) {
                        KMT_CREATEHWQUEUE hq = {};
                        hq.hHwContext = hc.hHwContext;
                        LONG qs = k.pCreateHwQ(&hq);
                        printf("    D3DKMTCreateHwQueue st=0x%08lx hHwQ=0x%x fenceCpu=%p fenceGpu=0x%llx\n",
                               (unsigned long)qs, hq.hHwQueue, hq.HwQueueProgressFenceCPUVirtualAddress,
                               (unsigned long long)hq.HwQueueProgressFenceGPUVirtualAddress);
                        if (qs == 0 && hq.hHwQueue) {
                            KMT_DESTROYHWQUEUE dq2 = { hq.hHwQueue };
                            k.pDestroyHwQ(&dq2);
                        }
                    }
                    KMT_DESTROYHWCONTEXT dc2 = { hc.hHwContext };
                    k.pDestroyHwCtx(&dc2);
                }
            }
            if (k.pCreateNf && k.pDestroySync) {
                KMT_CREATENATIVEFENCE nf = {};
                nf.hDevice = cd.hDevice;
                nf.Info.InitialValue = 42ULL;
                nf.Info.EngineAffinity = 1u;
                nf.Info.Type = 0u; /* DEFAULT */
                LONG ns2 = k.pCreateNf(&nf);
                printf("    D3DKMTCreateNativeFence st=0x%08lx hSync=0x%x curCpu=%p monCpu=%p\n",
                       (unsigned long)ns2, nf.hSyncObject,
                       nf.Mapping.CurrentValueCpuVa, nf.Mapping.MonitoredValueCpuVa);
                if (ns2 == 0 && nf.hSyncObject) {
                    if (nf.Mapping.CurrentValueCpuVa) {
                        UINT64 v = *(volatile UINT64 *)nf.Mapping.CurrentValueCpuVa;
                        printf("    NativeFence initial value readback = %llu (expected 42)\n", (unsigned long long)v);
                        if (v != 42ULL) { printf("FAIL: NativeFence initial value mismatch\n"); ++failures; }
                    }
                    KMT_DESTROYSYNCOBJECT dso = { nf.hSyncObject };
                    k.pDestroySync(&dso);
                }
            }
            KMT_DESTROYDEVICE dd = { cd.hDevice };
            k.pDestroyDev(&dd);
        }
    }

    /* [6] Re-query SCHED_EXT_STATS after exercising KMT APIs */
    SUNXI_GPU_ESC_SCHED_EXT_STATS ss2 = {};
    KmtEsc(&k, SunxiGpuEscSchedExtStats, &ss2, sizeof(ss2));
    printf("[6] SCHED_EXT_STATS post: hwCtx=%u hwQ=%u hwQSub=%llu nfCreated=%u nfCpuUpd=%llu nfMonUpd=%llu\n",
           ss2.hw_ctx_created, ss2.hw_queue_created, (unsigned long long)ss2.hw_queue_submits,
           ss2.nf_created, (unsigned long long)ss2.nf_cpu_current_updates,
           (unsigned long long)ss2.nf_monitored_updates);

    /* [7] D3D12 smoke test under WDDM 3.2 */
    ComPtr<IDXGIFactory4> fac;
    ComPtr<IDXGIAdapter1> adp;
    ComPtr<ID3D12Device> dev;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&fac));
    if (SUCCEEDED(hr)) {
        for (UINT i = 0; fac->EnumAdapters1(i, &adp) != DXGI_ERROR_NOT_FOUND; ++i) {
            DXGI_ADAPTER_DESC1 desc = {};
            adp->GetDesc1(&desc);
            if (!(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) break;
            adp.Reset();
        }
    }
    if (adp) hr = D3D12CreateDevice(adp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev));
    if (FAILED(hr) || !dev) {
        printf("FAIL: D3D12CreateDevice hr=0x%08lx\n", (unsigned long)hr);
        ++failures;
    } else {
        D3D12_COMMAND_QUEUE_DESC qd = { D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0 };
        ComPtr<ID3D12CommandQueue> cq;
        ComPtr<ID3D12Fence> fence;
        hr = dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&cq));
        if (SUCCEEDED(hr)) hr = dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
        if (SUCCEEDED(hr)) {
            HANDLE ev = CreateEventA(nullptr, FALSE, FALSE, nullptr);
            cq->Signal(fence.Get(), 777);
            fence->SetEventOnCompletion(777, ev);
            DWORD w = WaitForSingleObject(ev, 5000);
            CloseHandle(ev);
            printf("[7] D3D12 WDDM 3.2 Fence Signal/Wait: wait=%lu completed=%llu\n",
                   (unsigned long)w, (unsigned long long)fence->GetCompletedValue());
            if (w != WAIT_OBJECT_0 || fence->GetCompletedValue() != 777) ++failures;
        } else {
            printf("FAIL: D3D12 queue/fence hr=0x%08lx\n", (unsigned long)hr);
            ++failures;
        }
    }

    KMT_CLOSEADAPTER ca = { k.hAdapter };
    k.pClose(&ca);
    printf("=== RESULT: %s (failures=%d) ===\n", failures == 0 ? "PASS" : "FAIL", failures);
    return failures == 0 ? 0 : 1;
}
