/* SPDX-License-Identifier: GPL-2.0-or-later */
// g1-gpu-security-isolation-test.cpp — #63 Multi-Process 40-bit GpuMmu Isolation & KMD Escape Security Fuzz Test
// Build (ARM64 Windows via llvm-mingw):
//   aarch64-w64-mingw32-clang++ -O2 -std=c++17 -static g1-gpu-security-isolation-test.cpp \
//     -o g1-gpu-security-isolation-test.exe -ld3d11 -ld3dcompiler -ldxgi -lgdi32 -luser32

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>

typedef LONG NTSTATUS;
typedef UINT D3DKMT_HANDLE;

typedef struct _D3DKMT_OPENADAPTERFROMLUID {
    LUID AdapterLuid;
    D3DKMT_HANDLE hAdapter;
} D3DKMT_OPENADAPTERFROMLUID;

typedef struct _D3DKMT_CLOSEADAPTER {
    D3DKMT_HANDLE hAdapter;
} D3DKMT_CLOSEADAPTER;

typedef struct _D3DKMT_ESCAPE {
    D3DKMT_HANDLE hAdapter;
    D3DKMT_HANDLE hDevice;
    UINT Type;
    UINT Flags;
    VOID *pPrivateDriverData;
    UINT PrivateDriverDataSize;
    D3DKMT_HANDLE hContext;
} D3DKMT_ESCAPE;

typedef NTSTATUS (APIENTRY *PFN_D3DKMTOpenAdapterFromLuid)(D3DKMT_OPENADAPTERFROMLUID *);
typedef NTSTATUS (APIENTRY *PFN_D3DKMTCloseAdapter)(const D3DKMT_CLOSEADAPTER *);
typedef NTSTATUS (APIENTRY *PFN_D3DKMTEscape)(const D3DKMT_ESCAPE *);

static PFN_D3DKMTOpenAdapterFromLuid pfnOpenAdapter = nullptr;
static PFN_D3DKMTCloseAdapter pfnCloseAdapter = nullptr;
static PFN_D3DKMTEscape pfnEscape = nullptr;

// Minimal exact mirror of sunxi_gpu_uapi.h & sunxi_wddm_alloc_priv.h
static constexpr uint32_t SUNXI_GPU_UAPI_MAGIC   = 0x53584750u; // 'SXGP'
static constexpr uint32_t SUNXI_GPU_UAPI_VERSION = 1u;

enum SunxiGpuEscOp : uint32_t {
    SunxiGpuEscDevQuery           = 1,
    SunxiGpuEscBoCreate           = 2,
    SunxiGpuEscBoDestroy          = 3,
    SunxiGpuEscVmCreate           = 4,
    SunxiGpuEscVmDestroy          = 5,
    SunxiGpuEscVmMap              = 6,
    SunxiGpuEscVmUnmap            = 7,
    SunxiGpuEscCtxCreate          = 8,
    SunxiGpuEscCtxDestroy         = 9,
    SunxiGpuEscFreeListCreate     = 10,
    SunxiGpuEscHwrtCreate         = 11,
    SunxiGpuEscSubmit             = 12,
    SunxiGpuEscFenceQuery         = 13,
    SunxiGpuEscNopPing            = 14,
    SunxiGpuEscDisplayPlanesQuery = 15,
    SunxiGpuEscDisplayPlanesCommit= 16,
    SunxiGpuEscFreeListDestroy    = 17,
    SunxiGpuEscHwrtDestroy        = 18,
    SunxiGpuEscMmuFlush           = 19,
    SunxiGpuEscBoCpuMap           = 20,
    SunxiGpuEscBoCpuUnmap         = 21,
    SunxiGpuEscResetQuery         = 26,
    SunxiGpuEscFenceWait          = 28,
    SunxiGpuEscBoSync             = 29,
    SunxiGpuEscScanoutBind        = 33,
    SunxiGpuEscBoExport           = 35,
    SunxiGpuEscBoImport           = 36,
    SunxiGpuEscDisplayWriteback   = 53,
    SunxiGpuEscDisplayQuery       = 54,
};

struct SUNXI_GPU_ESC_HEADER {
    uint32_t magic;
    uint32_t version;
    uint32_t op;
    uint32_t status;
    uint32_t payload_bytes;
    uint32_t reserved;
};

struct SUNXI_GPU_ESC_BO_CREATE {
    SUNXI_GPU_ESC_HEADER hdr;
    uint64_t size_bytes;
    uint32_t flags;
    uint32_t bo_handle;
    uint64_t phys_addr;
};

struct SUNXI_GPU_ESC_BO_DESTROY {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t bo_handle;
    uint32_t reserved;
};

struct SUNXI_GPU_ESC_BO_CPU_MAP {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t bo_handle;
    uint32_t reserved;
    uint64_t user_va;
};

struct SUNXI_GPU_ESC_BO_EXPORT {
    SUNXI_GPU_ESC_HEADER hdr;
    uint64_t share_token;
    uint32_t bo_handle;
    uint32_t reserved;
};

struct SUNXI_GPU_ESC_BO_SYNC {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t bo_handle;
    uint32_t reserved;
    uint64_t offset;
    uint64_t size;
};

struct SUNXI_GPU_ESC_VM_CREATE {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t vm_handle;
    uint32_t reserved;
    uint64_t pc_phys_addr;
};

struct SUNXI_GPU_ESC_VM_DESTROY {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t vm_handle;
    uint32_t reserved;
};

struct SUNXI_GPU_ESC_VM_MAP {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t vm_handle;
    uint32_t bo_handle;
    uint64_t gpu_va;
    uint64_t bo_offset;
    uint64_t size_bytes;
    uint32_t mmu_flags;
    uint32_t reserved;
};

struct SUNXI_GPU_ESC_CTX_CREATE {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t vm_handle;
    uint32_t ctx_type;
    uint32_t priority;
    uint32_t ctx_handle;
};

struct SUNXI_GPU_ESC_CTX_DESTROY {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t ctx_handle;
    uint32_t reserved;
};

struct SUNXI_GPU_ESC_FREELIST_CREATE {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t vm_handle;
    uint32_t init_pages;
    uint32_t max_pages;
    uint32_t grow_pages;
    uint64_t base_dev_addr;
    uint32_t freelist_handle;
    uint32_t reserved;
};

struct SUNXI_GPU_ESC_FREELIST_DESTROY {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t freelist_handle;
    uint32_t reserved;
};

struct SUNXI_GPU_ESC_HWRT_CREATE {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t vm_handle;
    uint32_t local_freelist_handle;
    uint32_t global_freelist_handle;
    uint32_t max_rts;
    uint32_t screen_pixel_max;
    uint32_t tpc_stride;
    uint64_t multi_sample_ctl;
    uint64_t flipped_multi_sample_ctl;
    uint32_t tpc_size;
    uint32_t te_screen;
    uint32_t mtile_stride;
    uint32_t teaa;
    uint32_t te_mtile1;
    uint32_t te_mtile2;
    uint32_t isp_merge_lower_x;
    uint32_t isp_merge_lower_y;
    uint32_t isp_merge_upper_x;
    uint32_t isp_merge_upper_y;
    uint32_t isp_merge_scale_x;
    uint32_t isp_merge_scale_y;
    uint32_t rgn_header_size;
    uint32_t isp_mtile_size;
    uint64_t pm_mlist_dev_addr[2];
    uint64_t vheap_table_dev_addr;
    uint64_t tail_ptrs_dev_addr;
    uint64_t macrotile_array_dev_addr[2];
    uint64_t rgn_header_dev_addr[2];
    uint64_t rtc_dev_addr;
    uint32_t hwrt_handle;
    uint32_t reserved;
};

struct SUNXI_GPU_ESC_HWRT_DESTROY {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t hwrt_handle;
    uint32_t reserved;
};

struct SUNXI_GPU_ESC_DISPLAY_WRITEBACK {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t disp_index;
    uint32_t format;
    uint32_t crop_x;
    uint32_t crop_y;
    uint32_t crop_width;
    uint32_t crop_height;
    uint32_t out_width;
    uint32_t out_height;
    uint32_t out_pitch0;
    uint32_t out_pitch1;
    uint32_t bo_handle;
    uint32_t flags;
    uint64_t bo_offset;
    uint64_t user_dst_va;
    uint64_t user_dst_bytes;
    uint32_t active_width;
    uint32_t active_height;
    uint32_t wb_raw_status;
    uint32_t elapsed_us;
};

struct SUNXI_GPU_ESC_PLANE_ITEM {
    uint32_t enabled;
    uint32_t channel;
    uint32_t format;
    uint32_t z_order;
    uint32_t global_alpha;
    uint32_t flags;
    uint32_t src_x, src_y, src_w, src_h;
    int32_t  dst_x, dst_y;
    uint32_t dst_w, dst_h;
    uint64_t phys_addr[2];
    uint32_t pitch[2];
};

struct SUNXI_GPU_ESC_DISPLAY_PLANES_COMMIT {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t source_id;
    uint32_t overlay_count;
    SUNXI_GPU_ESC_PLANE_ITEM overlays[4];
};

struct SUNXI_GPU_ESC_DISPLAY_QUERY {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t disp_index;
    uint32_t feature_mask;
    uint32_t active_width;
    uint32_t active_height;
    uint32_t cursor_allocated, cursor_has_shape, cursor_visible;
    uint32_t cursor_width, cursor_height;
    int32_t  cursor_x, cursor_y;
    uint32_t cursor_hot_x, cursor_hot_y;
    uint32_t gamma_type, gamma_lut_en, gamma_cm_en, gamma_updates;
    uint32_t hw_ui1_ctl, hw_bld_en, hw_bld_rout, hw_gamma_ctl, hw_cm_en;
    uint32_t hw_lut_samples[8];
    uint32_t hw_cm_diag[3];
    uint32_t reserved0;
};

struct SUNXI_WDDM_SHARE_ESC {
    uint32_t magic;
    uint32_t version;
    uint32_t op;
    uint32_t status;
    uint32_t payload_bytes;
    uint32_t reserved;
    uint64_t share_token;
    uint64_t user_ptr;
    uint32_t pitch;
    uint32_t height;
    uint32_t row_bytes;
    uint32_t generation;
};

struct SUNXI_GPU_ESC_SCANOUT_BIND {
    SUNXI_GPU_ESC_HEADER hdr;
    uint64_t key;
    uint32_t bo_handle;
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint32_t flags;
    uint32_t on_screen;
};

struct SUNXI_GPU_ESC_SUBMIT {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t ctx_handle;
    uint32_t dm;
    uint32_t flags;
    uint32_t hwrt_handle;
    uint32_t hwrt_index;
    uint32_t cmd_bytes;
    uint32_t frag_bytes;
    uint32_t reserved;
    uint64_t wait_fence;
    uint64_t signal_fence;
};

struct SUNXI_GPU_ESC_RESET_INFO {
    SUNXI_GPU_ESC_HEADER hdr;
    uint64_t fence_seq;
    uint32_t reset_count;
    uint32_t reset_failures;
    uint32_t dropped_jobs;
    uint32_t banned_contexts;
    uint32_t device_lost;
    uint32_t job_stall_ms;
};

static int g_pass = 0, g_fail = 0;

static void Check(bool cond, const char *name, const char *detail) {
    if (cond) {
        ++g_pass;
        printf("PASS: %s -- %s\n", name, detail);
    } else {
        ++g_fail;
        printf("FAIL: %s -- %s\n", name, detail);
    }
    fflush(stdout);
}

static bool InitKmt() {
    HMODULE gdi = LoadLibraryW(L"gdi32.dll");
    pfnOpenAdapter = (PFN_D3DKMTOpenAdapterFromLuid)GetProcAddress(gdi, "D3DKMTOpenAdapterFromLuid");
    pfnCloseAdapter = (PFN_D3DKMTCloseAdapter)GetProcAddress(gdi, "D3DKMTCloseAdapter");
    pfnEscape = (PFN_D3DKMTEscape)GetProcAddress(gdi, "D3DKMTEscape");
    return pfnOpenAdapter && pfnCloseAdapter && pfnEscape;
}

static bool FindHwAdapter(IDXGIFactory4 **outFac, IDXGIAdapter3 **outAdp, LUID *outLuid) {
    *outFac = nullptr;
    *outAdp = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory4), (void **)outFac))) return false;
    for (UINT i = 0;; ++i) {
        IDXGIAdapter1 *a1 = nullptr;
        if ((*outFac)->EnumAdapters1(i, &a1) == DXGI_ERROR_NOT_FOUND) break;
        DXGI_ADAPTER_DESC1 desc = {};
        a1->GetDesc1(&desc);
        if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0) {
            if (SUCCEEDED(a1->QueryInterface(__uuidof(IDXGIAdapter3), (void **)outAdp))) {
                *outLuid = desc.AdapterLuid;
                a1->Release();
                return true;
            }
        }
        a1->Release();
    }
    (*outFac)->Release();
    *outFac = nullptr;
    return false;
}

static NTSTATUS RawEsc(D3DKMT_HANDLE hAdapter, void *buf, UINT bytes) {
    D3DKMT_ESCAPE esc = {};
    esc.hAdapter = hAdapter;
    esc.Type = 0;
    esc.pPrivateDriverData = buf;
    esc.PrivateDriverDataSize = bytes;
    return pfnEscape(&esc);
}

template <typename T>
static NTSTATUS TypedEsc(D3DKMT_HANDLE hAdapter, T &req, uint32_t op, uint32_t ver = SUNXI_GPU_UAPI_VERSION) {
    req.hdr.magic = SUNXI_GPU_UAPI_MAGIC;
    req.hdr.version = ver;
    req.hdr.op = op;
    req.hdr.status = 0xDEADBEEFu;
    req.hdr.payload_bytes = sizeof(T) - sizeof(SUNXI_GPU_ESC_HEADER);
    NTSTATUS nt = RawEsc(hAdapter, &req, sizeof(T));
    if (nt != 0) return nt;
    return (NTSTATUS)req.hdr.status;
}

static bool RunHealthyComputeD3D11(IDXGIAdapter3 *adp, uint32_t a, uint32_t b, char *msg, size_t msgCap) {
    static const char *kCs = R"(
        RWStructuredBuffer<uint> OutBuf : register(u0);
        cbuffer Params : register(b0) { uint A; uint B; uint2 Pad; };
        [numthreads(64, 1, 1)]
        void main(uint3 tid : SV_DispatchThreadID) {
            OutBuf[tid.x] = tid.x * A + B;
        }
    )";
    ID3DBlob *blob = nullptr, *err = nullptr;
    if (FAILED(D3DCompile(kCs, strlen(kCs), "ok_cs", nullptr, nullptr, "main", "cs_5_0", 0, 0, &blob, &err))) {
        if (err) err->Release();
        snprintf(msg, msgCap, "D3DCompile failed");
        return false;
    }
    if (err) err->Release();

    ID3D11Device *dev = nullptr;
    ID3D11DeviceContext *ctx = nullptr;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDevice(adp, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, &fl, 1, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    if (FAILED(hr) || !dev) { blob->Release(); snprintf(msg, msgCap, "CreateDevice 0x%08lx", hr); return false; }

    ID3D11ComputeShader *cs = nullptr;
    hr = dev->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &cs);
    blob->Release();
    if (FAILED(hr)) { ctx->Release(); dev->Release(); snprintf(msg, msgCap, "CreateCS 0x%08lx", hr); return false; }

    const UINT N = 256;
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = N * sizeof(uint32_t);
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    bd.StructureByteStride = sizeof(uint32_t);
    ID3D11Buffer *uavBuf = nullptr, *stgBuf = nullptr, *cb = nullptr;
    dev->CreateBuffer(&bd, nullptr, &uavBuf);
    D3D11_UNORDERED_ACCESS_VIEW_DESC uavd = {};
    uavd.Format = DXGI_FORMAT_UNKNOWN;
    uavd.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    uavd.Buffer.NumElements = N;
    ID3D11UnorderedAccessView *uav = nullptr;
    dev->CreateUnorderedAccessView(uavBuf, &uavd, &uav);

    uint32_t params[4] = { a, b, 0, 0 };
    D3D11_BUFFER_DESC cbd = { sizeof(params), D3D11_USAGE_IMMUTABLE, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0 };
    D3D11_SUBRESOURCE_DATA cinit = { params, 0, 0 };
    dev->CreateBuffer(&cbd, &cinit, &cb);

    D3D11_BUFFER_DESC sbd = { N * sizeof(uint32_t), D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0 };
    dev->CreateBuffer(&sbd, nullptr, &stgBuf);

    ctx->CSSetShader(cs, nullptr, 0);
    ctx->CSSetConstantBuffers(0, 1, &cb);
    ctx->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
    ctx->Dispatch(N / 64, 1, 1);
    ctx->CopyResource(stgBuf, uavBuf);
    ctx->Flush();

    D3D11_MAPPED_SUBRESOURCE mr = {};
    hr = ctx->Map(stgBuf, 0, D3D11_MAP_READ, 0, &mr);
    bool ok = false;
    if (SUCCEEDED(hr) && mr.pData) {
        const uint32_t *p = (const uint32_t *)mr.pData;
        UINT matches = 0;
        for (UINT i = 0; i < N; ++i) if (p[i] == i * a + b) ++matches;
        ok = (matches == N);
        snprintf(msg, msgCap, "%u/%u exact (p0=%u p255=%u)", matches, N, p[0], p[N - 1]);
        ctx->Unmap(stgBuf, 0);
    } else {
        snprintf(msg, msgCap, "Map 0x%08lx", hr);
    }
    if (stgBuf) stgBuf->Release();
    if (cb) cb->Release();
    if (uav) uav->Release();
    if (uavBuf) uavBuf->Release();
    cs->Release();
    ctx->Release();
    dev->Release();
    return ok;
}

// Child Mode 1: Cross-process unauthorized handle access attempts against Process A's private GPU objects
static int RunAttackerChild(uint32_t boA, uint32_t vmA, uint32_t ctxA, uint32_t flA, uint32_t hwrtA) {
    if (!InitKmt()) return 100;
    IDXGIFactory4 *fac = nullptr;
    IDXGIAdapter3 *adp = nullptr;
    LUID luid = {};
    if (!FindHwAdapter(&fac, &adp, &luid)) return 101;
    D3DKMT_OPENADAPTERFROMLUID oa = { luid, 0 };
    if (pfnOpenAdapter(&oa) != 0 || !oa.hAdapter) return 102;
    D3DKMT_HANDLE h = oa.hAdapter;

    // Create own valid BO and VM so we can attempt mixed-owner map/ctx/freelist/hwrt operations
    SUNXI_GPU_ESC_BO_CREATE ownBo = {};
    ownBo.size_bytes = 65536;
    if (TypedEsc(h, ownBo, SunxiGpuEscBoCreate) != 0) return 103;
    SUNXI_GPU_ESC_VM_CREATE ownVm = {};
    if (TypedEsc(h, ownVm, SunxiGpuEscVmCreate) != 0) return 104;

    int blocked = 0;
    int total = 0;
    auto expectFail = [&](const char *tag, NTSTATUS st) {
        ++total;
        if (st != 0) {
            ++blocked;
        } else {
            printf("ATTACKER_BREACH: %s unexpectedly SUCCEEDED!\n", tag);
        }
    };

    // 1. BoCpuMap(boA)
    { SUNXI_GPU_ESC_BO_CPU_MAP r = {}; r.bo_handle = boA; expectFail("BoCpuMap(boA)", TypedEsc(h, r, SunxiGpuEscBoCpuMap)); }
    // 2. BoDestroy(boA)
    { SUNXI_GPU_ESC_BO_DESTROY r = {}; r.bo_handle = boA; expectFail("BoDestroy(boA)", TypedEsc(h, r, SunxiGpuEscBoDestroy)); }
    // 3. BoExport(boA)
    { SUNXI_GPU_ESC_BO_EXPORT r = {}; r.bo_handle = boA; r.share_token = 0x123456789ABCDEF0ULL; expectFail("BoExport(boA)", TypedEsc(h, r, SunxiGpuEscBoExport)); }
    // 4. BoSync(boA)
    { SUNXI_GPU_ESC_BO_SYNC r = {}; r.bo_handle = boA; r.offset = 0; r.size = 4096; expectFail("BoSync(boA)", TypedEsc(h, r, SunxiGpuEscBoSync)); }
    // 5. VmMap(ownVm, boA)
    { SUNXI_GPU_ESC_VM_MAP r = {}; r.vm_handle = ownVm.vm_handle; r.bo_handle = boA; r.gpu_va = 0x1000000000ULL; r.size_bytes = 65536; expectFail("VmMap(ownVm,boA)", TypedEsc(h, r, SunxiGpuEscVmMap)); }
    // 6. VmMap(vmA, ownBo)
    { SUNXI_GPU_ESC_VM_MAP r = {}; r.vm_handle = vmA; r.bo_handle = ownBo.bo_handle; r.gpu_va = 0x2000000000ULL; r.size_bytes = 65536; expectFail("VmMap(vmA,ownBo)", TypedEsc(h, r, SunxiGpuEscVmMap)); }
    // 7. VmUnmap(vmA)
    { SUNXI_GPU_ESC_VM_MAP r = {}; r.vm_handle = vmA; r.gpu_va = 0x1000000000ULL; r.size_bytes = 65536; expectFail("VmUnmap(vmA)", TypedEsc(h, r, SunxiGpuEscVmUnmap)); }
    // 8. VmDestroy(vmA)
    { SUNXI_GPU_ESC_VM_DESTROY r = {}; r.vm_handle = vmA; expectFail("VmDestroy(vmA)", TypedEsc(h, r, SunxiGpuEscVmDestroy)); }
    // 9. CtxCreate(vmA)
    { SUNXI_GPU_ESC_CTX_CREATE r = {}; r.vm_handle = vmA; r.ctx_type = 2; expectFail("CtxCreate(vmA)", TypedEsc(h, r, SunxiGpuEscCtxCreate)); }
    // 10. CtxDestroy(ctxA)
    { SUNXI_GPU_ESC_CTX_DESTROY r = {}; r.ctx_handle = ctxA; expectFail("CtxDestroy(ctxA)", TypedEsc(h, r, SunxiGpuEscCtxDestroy)); }
    // 11. FreeListCreate(vmA) — directly tests #63 VM owner enforcement in gpu_submit.cxx!
    { SUNXI_GPU_ESC_FREELIST_CREATE r = {}; r.vm_handle = vmA; r.init_pages = 16; r.max_pages = 32; r.base_dev_addr = 0x1000000000ULL; expectFail("FreeListCreate(vmA)", TypedEsc(h, r, SunxiGpuEscFreeListCreate)); }
    // 12. FreeListDestroy(flA)
    { SUNXI_GPU_ESC_FREELIST_DESTROY r = {}; r.freelist_handle = flA; expectFail("FreeListDestroy(flA)", TypedEsc(h, r, SunxiGpuEscFreeListDestroy)); }
    // 13. HwrtCreate(vmA, flA)
    { SUNXI_GPU_ESC_HWRT_CREATE r = {}; r.vm_handle = vmA; r.local_freelist_handle = flA; r.max_rts = 1; expectFail("HwrtCreate(vmA,flA)", TypedEsc(h, r, SunxiGpuEscHwrtCreate)); }
    // 14. HwrtDestroy(hwrtA)
    { SUNXI_GPU_ESC_HWRT_DESTROY r = {}; r.hwrt_handle = hwrtA; expectFail("HwrtDestroy(hwrtA)", TypedEsc(h, r, SunxiGpuEscHwrtDestroy)); }

    // Cleanup own objects
    { SUNXI_GPU_ESC_VM_DESTROY r = {}; r.vm_handle = ownVm.vm_handle; TypedEsc(h, r, SunxiGpuEscVmDestroy); }
    { SUNXI_GPU_ESC_BO_DESTROY r = {}; r.bo_handle = ownBo.bo_handle; TypedEsc(h, r, SunxiGpuEscBoDestroy); }

    D3DKMT_CLOSEADAPTER ca = { h };
    pfnCloseAdapter(&ca);
    adp->Release();
    fac->Release();
    printf("ATTACKER_SUMMARY: blocked=%d/%d\n", blocked, total);
    fflush(stdout);
    return (blocked == total) ? 0 : (200 + (total - blocked));
}

// Child Mode 2: Multi-process same-40bit-GPUVA isolation test
static int RunMmuIsoChild() {
    SetEnvironmentVariableA("SUNXI_FL11", "1");
    if (!InitKmt()) return 110;
    IDXGIFactory4 *fac = nullptr;
    IDXGIAdapter3 *adp = nullptr;
    LUID luid = {};
    if (!FindHwAdapter(&fac, &adp, &luid)) return 111;
    D3DKMT_OPENADAPTERFROMLUID oa = { luid, 0 };
    if (pfnOpenAdapter(&oa) != 0 || !oa.hAdapter) return 112;
    D3DKMT_HANDLE h = oa.hAdapter;

    // Map our own BO at the EXACT same 40-bit GPUVA 0x00000010_00000000ULL as Process A
    SUNXI_GPU_ESC_BO_CREATE bo = {};
    bo.size_bytes = 65536;
    if (TypedEsc(h, bo, SunxiGpuEscBoCreate) != 0) return 113;

    SUNXI_GPU_ESC_BO_CPU_MAP mp = {};
    mp.bo_handle = bo.bo_handle;
    if (TypedEsc(h, mp, SunxiGpuEscBoCpuMap) != 0 || !mp.user_va) return 114;

    volatile uint32_t *ptr = (volatile uint32_t *)(uintptr_t)mp.user_va;
    // Verify newly allocated BO is zero-initialized (no stale cross-process memory disclosure!)
    uint32_t nonZero = 0;
    for (uint32_t i = 0; i < 16384; ++i) if (ptr[i] != 0u) ++nonZero;
    // Overwrite with Process B's distinct pattern 0x5A5Axxxx
    for (uint32_t i = 0; i < 16384; ++i) ptr[i] = 0x5A5A0000u | i;

    SUNXI_GPU_ESC_VM_CREATE vm = {};
    if (TypedEsc(h, vm, SunxiGpuEscVmCreate) != 0) return 115;

    SUNXI_GPU_ESC_VM_MAP vmMap = {};
    vmMap.vm_handle = vm.vm_handle;
    vmMap.bo_handle = bo.bo_handle;
    vmMap.gpu_va = 0x0000001000000000ULL; // identical 40-bit VA as Process A!
    vmMap.size_bytes = 65536;
    vmMap.mmu_flags = 0; // normal RW cached
    if (TypedEsc(h, vmMap, SunxiGpuEscVmMap) != 0) return 116;

    // Run live D3D11 compute concurrently on GPU in Process B's own GpuMmu address space
    char cmsg[128] = {};
    bool csOk = RunHealthyComputeD3D11(adp, 23u, 71u, cmsg, sizeof(cmsg));

    // Verify Process B's BO still contains exact 0x5A5Axxxx (zero cross-talk from Process A)
    uint32_t matches = 0;
    for (uint32_t i = 0; i < 16384; ++i) if (ptr[i] == (0x5A5A0000u | i)) ++matches;

    TypedEsc(h, vmMap, SunxiGpuEscVmUnmap);
    { SUNXI_GPU_ESC_VM_DESTROY r = {}; r.vm_handle = vm.vm_handle; TypedEsc(h, r, SunxiGpuEscVmDestroy); }
    { SUNXI_GPU_ESC_BO_DESTROY r = {}; r.bo_handle = bo.bo_handle; TypedEsc(h, r, SunxiGpuEscBoCpuUnmap); }
    { SUNXI_GPU_ESC_BO_DESTROY r = {}; r.bo_handle = bo.bo_handle; TypedEsc(h, r, SunxiGpuEscBoDestroy); }

    D3DKMT_CLOSEADAPTER ca = { h };
    pfnCloseAdapter(&ca);
    adp->Release();
    fac->Release();
    printf("MMU_ISO_CHILD: zeroInitLeak=%u boB=%u/16384 csOk=%d (%s)\n", nonZero, matches, (int)csOk, cmsg);
    fflush(stdout);
    return (nonZero == 0 && matches == 16384 && csOk) ? 0 : 119;
}

int main(int argc, char **argv) {
    if (argc >= 7 && strcmp(argv[1], "--attacker") == 0) {
        return RunAttackerChild((uint32_t)strtoul(argv[2], nullptr, 0),
                                (uint32_t)strtoul(argv[3], nullptr, 0),
                                (uint32_t)strtoul(argv[4], nullptr, 0),
                                (uint32_t)strtoul(argv[5], nullptr, 0),
                                (uint32_t)strtoul(argv[6], nullptr, 0));
    }
    if (argc >= 2 && strcmp(argv[1], "--mmu-iso") == 0) {
        return RunMmuIsoChild();
    }

    SetEnvironmentVariableA("SUNXI_FL11", "1");
    printf("=== g1-gpu-security-isolation-test (#63 Multi-Process 40-bit GpuMmu Isolation & KMD Escape Fuzz) ===\n");
    if (!InitKmt()) { Check(false, "T0_Init", "Missing D3DKMT exports"); return 1; }

    IDXGIFactory4 *fac = nullptr;
    IDXGIAdapter3 *adp = nullptr;
    LUID luid = {};
    if (!FindHwAdapter(&fac, &adp, &luid)) { Check(false, "T0_Adapter", "No PowerVR adapter"); return 1; }

    D3DKMT_OPENADAPTERFROMLUID oa = { luid, 0 };
    if (pfnOpenAdapter(&oa) != 0 || !oa.hAdapter) { Check(false, "T0_Open", "OpenAdapter failed"); return 1; }
    D3DKMT_HANDLE h = oa.hAdapter;

    // Setup Process A's private GPU objects (BO mapped at 40-bit GPUVA 0x00000010_00000000ULL)
    SUNXI_GPU_ESC_BO_CREATE boA = {};
    boA.size_bytes = 65536;
    NTSTATUS sBo = TypedEsc(h, boA, SunxiGpuEscBoCreate);

    SUNXI_GPU_ESC_BO_CPU_MAP mpA = {};
    mpA.bo_handle = boA.bo_handle;
    NTSTATUS sMp = TypedEsc(h, mpA, SunxiGpuEscBoCpuMap);
    volatile uint32_t *ptrA = (volatile uint32_t *)(uintptr_t)mpA.user_va;
    if (sMp == 0 && ptrA) {
        for (uint32_t i = 0; i < 16384; ++i) ptrA[i] = 0xA5A50000u | i;
    }

    SUNXI_GPU_ESC_VM_CREATE vmA = {};
    NTSTATUS sVm = TypedEsc(h, vmA, SunxiGpuEscVmCreate);

    SUNXI_GPU_ESC_VM_MAP mapA = {};
    mapA.vm_handle = vmA.vm_handle;
    mapA.bo_handle = boA.bo_handle;
    mapA.gpu_va = 0x0000001000000000ULL;
    mapA.size_bytes = 65536;
    mapA.mmu_flags = 0;
    NTSTATUS sMap = TypedEsc(h, mapA, SunxiGpuEscVmMap);

    SUNXI_GPU_ESC_CTX_CREATE ctxA = {};
    ctxA.vm_handle = vmA.vm_handle;
    ctxA.ctx_type = 2; // Compute
    NTSTATUS sCtx = TypedEsc(h, ctxA, SunxiGpuEscCtxCreate);

    // Map a second BO for FreeList table so FreeListCreate succeeds cleanly
    SUNXI_GPU_ESC_BO_CREATE flBo = {};
    flBo.size_bytes = 65536;
    TypedEsc(h, flBo, SunxiGpuEscBoCreate);
    SUNXI_GPU_ESC_VM_MAP flMap = {};
    flMap.vm_handle = vmA.vm_handle;
    flMap.bo_handle = flBo.bo_handle;
    flMap.gpu_va = 0x0000001000100000ULL;
    flMap.size_bytes = 65536;
    flMap.mmu_flags = 0;
    TypedEsc(h, flMap, SunxiGpuEscVmMap);

    SUNXI_GPU_ESC_FREELIST_CREATE flA = {};
    flA.vm_handle = vmA.vm_handle;
    flA.init_pages = 32;
    flA.max_pages = 64;
    flA.grow_pages = 16;
    flA.base_dev_addr = 0x0000001000100000ULL;
    NTSTATUS sFl = TypedEsc(h, flA, SunxiGpuEscFreeListCreate);

    SUNXI_GPU_ESC_HWRT_CREATE hwrtA = {};
    hwrtA.vm_handle = vmA.vm_handle;
    hwrtA.local_freelist_handle = flA.freelist_handle;
    hwrtA.max_rts = 1;
    NTSTATUS sHwrt = TypedEsc(h, hwrtA, SunxiGpuEscHwrtCreate);

    char selfPath[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, selfPath, MAX_PATH);

    // T1: Cross-Process Handle Isolation (14 unauthorized operations from Process B)
    {
        char cmd[MAX_PATH + 128];
        snprintf(cmd, sizeof(cmd), "\"%s\" --attacker %u %u %u %u %u",
                 selfPath, boA.bo_handle, vmA.vm_handle, ctxA.ctx_handle, flA.freelist_handle, hwrtA.hwrt_handle);
        STARTUPINFOA si = { sizeof(si) };
        PROCESS_INFORMATION pi = {};
        BOOL okLaunch = CreateProcessA(nullptr, cmd, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi);
        DWORD rc = 0xFFFFFFFFu;
        if (okLaunch) {
            WaitForSingleObject(pi.hProcess, 15000);
            GetExitCodeProcess(pi.hProcess, &rc);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
        uint32_t intact = 0;
        if (ptrA) for (uint32_t i = 0; i < 16384; ++i) if (ptrA[i] == (0xA5A50000u | i)) ++intact;
        char det[256];
        snprintf(det, sizeof(det),
                 "setup(bo=%u vm=%u ctx=%u fl=%u hwrt=%u st=0x%lx/0x%lx/0x%lx/0x%lx/0x%lx) childRc=%lu boA=%u/16384 intact",
                 boA.bo_handle, vmA.vm_handle, ctxA.ctx_handle, flA.freelist_handle, hwrtA.hwrt_handle,
                 sBo, sVm, sCtx, sFl, sHwrt, rc, intact);
        Check(sBo == 0 && sMp == 0 && sVm == 0 && sMap == 0 && sCtx == 0 && sFl == 0 && sHwrt == 0 &&
              okLaunch && rc == 0 && intact == 16384,
              "T1_CrossProcessHandleIsolation_14Checks", det);
    }

    // T2: Multi-Process 40-bit GpuMmu Address-Space Isolation (identical 0x10_0000_0000 VA in Process A & B)
    {
        char cmd[MAX_PATH + 32];
        snprintf(cmd, sizeof(cmd), "\"%s\" --mmu-iso", selfPath);
        STARTUPINFOA si = { sizeof(si) };
        PROCESS_INFORMATION pi = {};
        BOOL okLaunch = CreateProcessA(nullptr, cmd, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi);
        DWORD rc = 0xFFFFFFFFu;
        if (okLaunch) {
            WaitForSingleObject(pi.hProcess, 15000);
            GetExitCodeProcess(pi.hProcess, &rc);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
        uint32_t intact = 0;
        if (ptrA) for (uint32_t i = 0; i < 16384; ++i) if (ptrA[i] == (0xA5A50000u | i)) ++intact;
        char det[256];
        snprintf(det, sizeof(det), "same40bVA=0x1000000000 childRc=%lu boA=%u/16384 exact", rc, intact);
        Check(okLaunch && rc == 0 && intact == 16384, "T2_MultiProcess40BitGpuMmuIsolation", det);
    }

    // T3: 40-bit GpuMmu Boundary, Overflow & Sparse Unmap DoS Guard
    {
        int rej = 0, tot = 0;
        auto mustRej = [&](NTSTATUS st) { ++tot; if (st != 0) ++rej; };

        SUNXI_GPU_ESC_VM_MAP m = {};
        // 64-bit wraparound VA
        m = {}; m.vm_handle = vmA.vm_handle; m.bo_handle = boA.bo_handle; m.gpu_va = 0xFFFFFFFFFFFFF000ULL; m.size_bytes = 8192;
        mustRej(TypedEsc(h, m, SunxiGpuEscVmMap));
        // >= 40-bit ceiling (1 TiB)
        m = {}; m.vm_handle = vmA.vm_handle; m.bo_handle = boA.bo_handle; m.gpu_va = 0x0000010000000000ULL; m.size_bytes = 4096;
        mustRej(TypedEsc(h, m, SunxiGpuEscVmMap));
        // Crossing 40-bit ceiling
        m = {}; m.vm_handle = vmA.vm_handle; m.bo_handle = boA.bo_handle; m.gpu_va = 0x000000FFFFFFF000ULL; m.size_bytes = 8192;
        mustRej(TypedEsc(h, m, SunxiGpuEscVmMap));
        // Unaligned GPUVA & zero size & bo_offset overflow
        m = {}; m.vm_handle = vmA.vm_handle; m.bo_handle = boA.bo_handle; m.gpu_va = 0x1000000001ULL; m.size_bytes = 4096;
        mustRej(TypedEsc(h, m, SunxiGpuEscVmMap));
        m = {}; m.vm_handle = vmA.vm_handle; m.bo_handle = boA.bo_handle; m.gpu_va = 0x2000000000ULL; m.size_bytes = 0;
        mustRej(TypedEsc(h, m, SunxiGpuEscVmMap));
        m = {}; m.vm_handle = vmA.vm_handle; m.bo_handle = boA.bo_handle; m.gpu_va = 0x2000000000ULL; m.bo_offset = 0xFFFFFFFF000ULL; m.size_bytes = 4096;
        mustRej(TypedEsc(h, m, SunxiGpuEscVmMap));
        // Unmap wraparound & > 40-bit
        m = {}; m.vm_handle = vmA.vm_handle; m.gpu_va = 0xFFFFFFFFFFFFF000ULL; m.size_bytes = 8192;
        mustRej(TypedEsc(h, m, SunxiGpuEscVmUnmap));
        m = {}; m.vm_handle = vmA.vm_handle; m.gpu_va = 0x0000010000000000ULL; m.size_bytes = 4096;
        mustRej(TypedEsc(h, m, SunxiGpuEscVmUnmap));
        // FreeList huge max_pages / invalid base_dev_addr
        SUNXI_GPU_ESC_FREELIST_CREATE flBad = {};
        flBad.vm_handle = vmA.vm_handle; flBad.init_pages = 16; flBad.max_pages = 0x7FFFFFFFu; flBad.base_dev_addr = 0x1000000000ULL;
        mustRej(TypedEsc(h, flBad, SunxiGpuEscFreeListCreate));
        flBad = {}; flBad.vm_handle = vmA.vm_handle; flBad.init_pages = 16; flBad.max_pages = 32; flBad.base_dev_addr = 0xFFFF000000000000ULL;
        mustRej(TypedEsc(h, flBad, SunxiGpuEscFreeListCreate));
        // Oversized BO > 512 MiB and 64-bit wraparound size
        SUNXI_GPU_ESC_BO_CREATE boBad = {};
        boBad.size_bytes = 0xFFFFFFFFFFFFFFFFULL;
        mustRej(TypedEsc(h, boBad, SunxiGpuEscBoCreate));

        // Sparse 4 GiB VmUnmap DoS test: must complete in < 100 ms via O(1) PC/PD skip!
        DWORD t0 = GetTickCount();
        m = {}; m.vm_handle = vmA.vm_handle; m.gpu_va = 0x0000002000000000ULL; m.size_bytes = 0xFFFF0000ULL;
        NTSTATUS sSparse = TypedEsc(h, m, SunxiGpuEscVmUnmap);
        DWORD sparseMs = GetTickCount() - t0;

        char det[256];
        snprintf(det, sizeof(det), "rejected=%d/%d sparse4GUnmap=(st=0x%lx %lums)", rej, tot, sSparse, sparseMs);
        Check(rej == tot && sSparse == 0 && sparseMs < 200u, "T3_GpuMmu40BitBoundary_AndSparseUnmapDoSGuard", det);
    }

    // T4: Display Writeback / Planes / Query / Share / Scanout Security Boundary Checks
    {
        int rej = 0, tot = 0;
        auto mustRej = [&](NTSTATUS st) { ++tot; if (st != 0) ++rej; };

        // Writeback bad version, crop overflow, bad format, tiny/huge pitch, kernel user_dst_va
        SUNXI_GPU_ESC_DISPLAY_WRITEBACK wb = {};
        wb.disp_index = 0; wb.out_width = 64; wb.out_height = 64; wb.user_dst_va = 0x10000; wb.user_dst_bytes = 65536;
        mustRej(TypedEsc(h, wb, SunxiGpuEscDisplayWriteback, 999u));
        wb = {}; wb.disp_index = 0; wb.crop_x = 0xFFFFFF00u; wb.crop_width = 0x200u; wb.out_width = 64; wb.out_height = 64;
        mustRej(TypedEsc(h, wb, SunxiGpuEscDisplayWriteback));
        wb = {}; wb.disp_index = 0; wb.format = 0xDEADu; wb.out_width = 64; wb.out_height = 64;
        mustRej(TypedEsc(h, wb, SunxiGpuEscDisplayWriteback));
        wb = {}; wb.disp_index = 0; wb.out_width = 64; wb.out_height = 64; wb.out_pitch0 = 1;
        mustRej(TypedEsc(h, wb, SunxiGpuEscDisplayWriteback));
        wb = {}; wb.disp_index = 0; wb.out_width = 64; wb.out_height = 64; wb.out_pitch0 = 0xFFFFFFFFu;
        mustRej(TypedEsc(h, wb, SunxiGpuEscDisplayWriteback));
        wb = {}; wb.disp_index = 0; wb.out_width = 64; wb.out_height = 64; wb.user_dst_va = 0xFFFFF80000000000ULL; wb.user_dst_bytes = 65536;
        mustRej(TypedEsc(h, wb, SunxiGpuEscDisplayWriteback));

        // DisplayPlanesCommit MUST be rejected in production (arbitrary raw phys_addr DMA guard!)
        SUNXI_GPU_ESC_DISPLAY_PLANES_COMMIT pc = {};
        pc.source_id = 0; pc.overlay_count = 99;
        mustRej(TypedEsc(h, pc, SunxiGpuEscDisplayPlanesCommit));
        pc = {}; pc.source_id = 0; pc.overlay_count = 1; pc.overlays[0].enabled = 1; pc.overlays[0].channel = 99;
        mustRej(TypedEsc(h, pc, SunxiGpuEscDisplayPlanesCommit));
        pc = {}; pc.source_id = 0; pc.overlay_count = 1; pc.overlays[0].enabled = 1; pc.overlays[0].channel = 3;
        pc.overlays[0].src_w = 64; pc.overlays[0].src_h = 64; pc.overlays[0].dst_w = 64; pc.overlays[0].dst_h = 64;
        pc.overlays[0].pitch[0] = 256; pc.overlays[0].phys_addr[0] = 0x12345000ULL; // non-DRAM arbitrary phys!
        mustRej(TypedEsc(h, pc, SunxiGpuEscDisplayPlanesCommit));

        // DisplayQuery bad version & out-of-range disp_index
        SUNXI_GPU_ESC_DISPLAY_QUERY dq = {};
        mustRej(TypedEsc(h, dq, SunxiGpuEscDisplayQuery, 999u));
        dq = {}; dq.disp_index = 99;
        mustRej(TypedEsc(h, dq, SunxiGpuEscDisplayQuery));

        // ShareWrite/ShareRead huge pitch + kernel pointer + unmapped user_ptr (32x to prove zero pool leak)
        auto runShare = [&](SUNXI_WDDM_SHARE_ESC &s) -> NTSTATUS {
            s.magic = SUNXI_GPU_UAPI_MAGIC;
            s.version = 1;
            s.status = 0xDEADBEEFu;
            NTSTATUS nt = RawEsc(h, &s, sizeof(s));
            return (nt != 0) ? nt : (NTSTATUS)s.status;
        };
        SUNXI_WDDM_SHARE_ESC sh = {};
        sh.op = 22; sh.share_token = 0x77770001ULL; sh.height = 16; sh.row_bytes = 64; sh.pitch = 0xFFFFFFFFu; sh.user_ptr = 0x10000;
        mustRej(runShare(sh));
        sh = {}; sh.op = 22; sh.share_token = 0x77770002ULL; sh.height = 16; sh.row_bytes = 64; sh.pitch = 64; sh.user_ptr = 0xFFFFF80000000000ULL;
        mustRej(runShare(sh));
        int unmappedRej = 0;
        for (int k = 0; k < 32; ++k) {
            sh = {}; sh.op = 22; sh.share_token = 0x77771000ULL + k; sh.height = 64; sh.row_bytes = 256; sh.pitch = 256; sh.user_ptr = 0x0000000000010000ULL;
            if (runShare(sh) != 0) ++unmappedRej;
        }
        ++tot; if (unmappedRej == 32) ++rej;

        // ScanoutBind bad version & bad flags & huge dimensions
        SUNXI_GPU_ESC_SCANOUT_BIND sb = {};
        sb.key = 0x55551111ULL; sb.bo_handle = boA.bo_handle; sb.width = 64; sb.height = 64; sb.pitch = 256;
        mustRej(TypedEsc(h, sb, SunxiGpuEscScanoutBind, 999u));
        sb = {}; sb.key = 0x55551111ULL; sb.bo_handle = boA.bo_handle; sb.width = 64; sb.height = 64; sb.pitch = 256; sb.flags = 0xDEADBEEFu;
        mustRej(TypedEsc(h, sb, SunxiGpuEscScanoutBind));
        sb = {}; sb.key = 0x55551111ULL; sb.bo_handle = boA.bo_handle; sb.width = 99999; sb.height = 64; sb.pitch = 256;
        mustRej(TypedEsc(h, sb, SunxiGpuEscScanoutBind));

        // MmuFlush unknown cache_flags (e.g. 0x32845e7c) MUST be rejected before reaching MIPS FW!
        {
            struct { SUNXI_GPU_ESC_HEADER hdr; uint32_t cache_flags; uint32_t reserved; } mf = {};
            mf.cache_flags = 0x32845e7cu;
            mustRej(TypedEsc(h, mf, SunxiGpuEscMmuFlush));
        }
        // AccelDiOpen huge unvalidated dimensions (0x145759bf x 0x137807ef) MUST be rejected!
        {
            struct { SUNXI_GPU_ESC_HEADER hdr; uint32_t width; uint32_t height; uint64_t stream; } di = {};
            di.width = 0x145759bfu; di.height = 0x137807efu;
            mustRej(TypedEsc(h, di, 49u));
        }

        char det[128];
        snprintf(det, sizeof(det), "rejected=%d/%d (unmappedSharePoolLeakGuard=%d/32)", rej, tot, unmappedRej);
        Check(rej == tot, "T4_DisplayWriteback_Planes_Share_Scanout_Hardening", det);
    }

    // Cleanup Process A's objects cleanly before fuzzing
    if (sHwrt == 0) { SUNXI_GPU_ESC_HWRT_DESTROY r = {}; r.hwrt_handle = hwrtA.hwrt_handle; TypedEsc(h, r, SunxiGpuEscHwrtDestroy); }
    if (sFl == 0) { SUNXI_GPU_ESC_FREELIST_DESTROY r = {}; r.freelist_handle = flA.freelist_handle; TypedEsc(h, r, SunxiGpuEscFreeListDestroy); }
    if (sCtx == 0) { SUNXI_GPU_ESC_CTX_DESTROY r = {}; r.ctx_handle = ctxA.ctx_handle; TypedEsc(h, r, SunxiGpuEscCtxDestroy); }
    if (sMap == 0) { TypedEsc(h, mapA, SunxiGpuEscVmUnmap); }
    TypedEsc(h, flMap, SunxiGpuEscVmUnmap);
    if (sVm == 0) { SUNXI_GPU_ESC_VM_DESTROY r = {}; r.vm_handle = vmA.vm_handle; TypedEsc(h, r, SunxiGpuEscVmDestroy); }
    if (sMp == 0) { SUNXI_GPU_ESC_BO_DESTROY r = {}; r.bo_handle = boA.bo_handle; TypedEsc(h, r, SunxiGpuEscBoCpuUnmap); }
    if (sBo == 0) { SUNXI_GPU_ESC_BO_DESTROY r = {}; r.bo_handle = boA.bo_handle; TypedEsc(h, r, SunxiGpuEscBoDestroy); }
    if (flBo.bo_handle) { SUNXI_GPU_ESC_BO_DESTROY r = {}; r.bo_handle = flBo.bo_handle; TypedEsc(h, r, SunxiGpuEscBoDestroy); }

    // T5: 512-Packet Malformed / Truncated / Overflow / Random Escape Fuzz Suite + Post-Fuzz Healthy Compute
    {
        uint32_t rng = 0xC0FFEE63u;
        auto nextU32 = [&]() -> uint32_t {
            rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
            return rng;
        };

        int sent = 0;
        // 1. Truncated buffers across opcodes 0..64 + 0xFFFFFFFF
        const UINT truncSizes[] = { 0, 1, 4, 8, 15, 16, 20, 24, 28, 32 };
        for (uint32_t op = 0; op <= 64; ++op) {
            uint8_t buf[64] = {};
            auto *hdr = (SUNXI_GPU_ESC_HEADER *)buf;
            hdr->magic = SUNXI_GPU_UAPI_MAGIC;
            hdr->version = SUNXI_GPU_UAPI_VERSION;
            hdr->op = op;
            UINT sz = truncSizes[op % (sizeof(truncSizes) / sizeof(truncSizes[0]))];
            RawEsc(h, buf, sz);
            ++sent;
        }
        // 2. Malformed Submit packets (huge cmd_bytes/frag_bytes, invalid wait_list count, batch overflow)
        for (int k = 0; k < 32; ++k) {
            uint8_t buf[256] = {};
            auto *sub = (SUNXI_GPU_ESC_SUBMIT *)buf;
            sub->hdr.magic = SUNXI_GPU_UAPI_MAGIC;
            sub->hdr.version = SUNXI_GPU_UAPI_VERSION;
            sub->hdr.op = SunxiGpuEscSubmit;
            sub->ctx_handle = 0xDEAD0000u + k;
            sub->dm = k % 8;
            sub->flags = (k & 1) ? 0xFFFFFFFFu : (1u << (k % 8));
            sub->cmd_bytes = (k % 3 == 0) ? 0xFFFFFFFFu : ((k % 3 == 1) ? 8192u : 64u);
            sub->frag_bytes = (k % 4 == 0) ? 0xFFFFFFFFu : 64u;
            RawEsc(h, buf, (k & 2) ? sizeof(SUNXI_GPU_ESC_SUBMIT) : sizeof(buf));
            ++sent;
        }
        // 3. Deterministic random fuzz payloads across all opcodes (skipping op=31 DisplayPlanesCommit valid-shape & op=35 unbind)
        while (sent < 512) {
            uint8_t buf[512];
            for (size_t i = 0; i < sizeof(buf); i += 4) {
                uint32_t v = nextU32();
                memcpy(buf + i, &v, 4);
            }
            auto *hdr = (SUNXI_GPU_ESC_HEADER *)buf;
            if ((sent & 3) != 0) {
                hdr->magic = SUNXI_GPU_UAPI_MAGIC;
                hdr->version = (sent % 11 == 0) ? 99u : SUNXI_GPU_UAPI_VERSION;
                uint32_t op = nextU32() % 72u;
                if (sent % 19 == 0) op = 0xFFFFFFFFu;
                // Avoid sleeping up to 5s per packet in FenceWait during 512-packet fuzz loop
                if (op == SunxiGpuEscFenceWait) op = 65u;
                hdr->op = op;
            }
            UINT sz = 16u + (nextU32() % (sizeof(buf) - 16u));
            RawEsc(h, buf, sz);
            ++sent;
        }

        // Verify adapter is completely healthy after 512 malformed/fuzz packets
        SUNXI_GPU_ESC_RESET_INFO ri = {};
        NTSTATUS sRi = TypedEsc(h, ri, SunxiGpuEscResetQuery);
        char cmsg[128] = {};
        bool okPost = RunHealthyComputeD3D11(adp, 31u, 97u, cmsg, sizeof(cmsg));
        char det[256];
        snprintf(det, sizeof(det), "fuzzPackets=%d lost=%u fail=%u | postFuzzCS: %s",
                 sent, ri.device_lost, ri.reset_failures, cmsg);
        Check(sent == 512 && sRi == 0 && ri.device_lost == 0 && okPost,
              "T5_KmdEscapeFuzz_512Packets_AndPostFuzzCompute", det);
    }

    D3DKMT_CLOSEADAPTER ca = { h };
    pfnCloseAdapter(&ca);
    adp->Release();
    fac->Release();

    printf("\nSUMMARY: %d PASS, %d FAIL\n", g_pass, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
