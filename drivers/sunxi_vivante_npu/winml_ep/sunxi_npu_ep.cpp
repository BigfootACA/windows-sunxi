/* SPDX-License-Identifier: GPL-2.0-or-later */
/* A733 NPU diagnostics through the MCDM adapter. */
#define WIN32_NO_STATUS
#include <windows.h>
#undef WIN32_NO_STATUS
#include <ntstatus.h>
typedef LONG NTSTATUS;
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <d3dkmthk.h>

#ifndef SUNXI_NPU_EP_BUILD_DLL
#define SUNXI_NPU_EP_BUILD_DLL
#endif
#include "sunxi_npu_ep.h"
#include "vip_float_conv.h"
#include "../vip_nbg.h"
#include "nbg_cache.h"
#include <memory>
#include <new>
#include "../sunxi_npu_mcdm_uapi.h"

namespace {

typedef NTSTATUS (APIENTRY *PFN_D3DKMT_ENUMADAPTERS3)(D3DKMT_ENUMADAPTERS3 *);
typedef NTSTATUS (APIENTRY *PFN_D3DKMT_QUERYADAPTERINFO)(const D3DKMT_QUERYADAPTERINFO *);
typedef NTSTATUS (APIENTRY *PFN_D3DKMT_CLOSEADAPTER)(const D3DKMT_CLOSEADAPTER *);
typedef NTSTATUS (APIENTRY *PFN_D3DKMT_CREATEDEVICE)(D3DKMT_CREATEDEVICE *);
typedef NTSTATUS (APIENTRY *PFN_D3DKMT_DESTROYDEVICE)(const D3DKMT_DESTROYDEVICE *);
typedef NTSTATUS (APIENTRY *PFN_D3DKMT_ESCAPE)(const D3DKMT_ESCAPE *);

struct KmtApi {
    HMODULE                     Gdi32;
    PFN_D3DKMT_ENUMADAPTERS3    EnumAdapters3;
    PFN_D3DKMT_QUERYADAPTERINFO QueryAdapterInfo;
    PFN_D3DKMT_CLOSEADAPTER     CloseAdapter;
    PFN_D3DKMT_CREATEDEVICE     CreateDevice;
    PFN_D3DKMT_DESTROYDEVICE    DestroyDevice;
    PFN_D3DKMT_ESCAPE           Escape;
};

static bool LoadKmtApi(KmtApi *k)
{
    memset(k, 0, sizeof(*k));
    k->Gdi32 = GetModuleHandleW(L"gdi32.dll");
    if (!k->Gdi32) k->Gdi32 = LoadLibraryW(L"gdi32.dll");
    if (!k->Gdi32) return false;

    k->EnumAdapters3    = reinterpret_cast<PFN_D3DKMT_ENUMADAPTERS3>(GetProcAddress(k->Gdi32, "D3DKMTEnumAdapters3"));
    k->QueryAdapterInfo = reinterpret_cast<PFN_D3DKMT_QUERYADAPTERINFO>(GetProcAddress(k->Gdi32, "D3DKMTQueryAdapterInfo"));
    k->CloseAdapter     = reinterpret_cast<PFN_D3DKMT_CLOSEADAPTER>(GetProcAddress(k->Gdi32, "D3DKMTCloseAdapter"));
    k->CreateDevice     = reinterpret_cast<PFN_D3DKMT_CREATEDEVICE>(GetProcAddress(k->Gdi32, "D3DKMTCreateDevice"));
    k->DestroyDevice    = reinterpret_cast<PFN_D3DKMT_DESTROYDEVICE>(GetProcAddress(k->Gdi32, "D3DKMTDestroyDevice"));
    k->Escape           = reinterpret_cast<PFN_D3DKMT_ESCAPE>(GetProcAddress(k->Gdi32, "D3DKMTEscape"));

    return k->EnumAdapters3 && k->QueryAdapterInfo && k->CloseAdapter &&
           k->CreateDevice && k->DestroyDevice && k->Escape;
}

// Query the physical PnP identity before issuing the vendor-private query.
// EnumAdapters3 includes graphics adapters as well as compute accelerators.
static bool IsVipAdapter(const KmtApi &kmt, D3DKMT_HANDLE adapter)
{
    WCHAR path[512] = {};
    UINT size = ARRAYSIZE(path);
    D3DKMT_QUERY_PHYSICAL_ADAPTER_PNP_KEY key = {};
    key.PnPKeyType = D3DKMT_PNP_KEY_HARDWARE;
    key.pDest = path;
    key.pCchDest = &size;
    D3DKMT_QUERYADAPTERINFO query = {};
    query.hAdapter = adapter;
    query.Type = KMTQAITYPE_PHYSICALADAPTERPNPKEY;
    query.pPrivateDriverData = &key;
    query.PrivateDriverDataSize = sizeof(key);
    if (kmt.QueryAdapterInfo(&query) != STATUS_SUCCESS || size > ARRAYSIZE(path)) return false;
    path[ARRAYSIZE(path) - 1] = 0;
    const WCHAR id[] = L"ACPI\\RADXA920\\";
    for (const WCHAR *p = path; *p; ++p) {
        if ((p == path || p[-1] == L'\\') && _wcsnicmp(p, id, ARRAYSIZE(id) - 1) == 0)
            return true;
    }
    return false;
}

} // namespace

struct _SUNXI_NPU_EP_HANDLE {
    KmtApi                         Kmt;
    D3DKMT_HANDLE                  Adapter;
    D3DKMT_HANDLE                  Device;
    LUID                           AdapterLuid;
    SUNXI_NPU_ADAPTER_PRIVATE_DATA Priv;
    volatile LONG64                RequestId;
    NbgCache                       Graph;
};

static NTSTATUS InvokeEscape(SUNXI_NPU_EP_HANDLE h, void *buf, UINT bytes)
{
    if (!h || !buf || bytes < sizeof(SUNXI_NPU_ESCAPE_HEADER)) return STATUS_INVALID_PARAMETER;
    D3DKMT_ESCAPE esc = {};
    esc.hAdapter = h->Adapter;
    esc.hDevice = h->Device;
    esc.Type = D3DKMT_ESCAPE_DRIVERPRIVATE;
    const uint32_t operation = static_cast<SUNXI_NPU_ESCAPE_HEADER *>(buf)->Op;
    esc.Flags.HardwareAccess = operation == SunxiNpuEscClockStatus || operation == SunxiNpuEscHealth ||
                               operation == SunxiNpuEscMemory ? 0u : 1u;
    esc.pPrivateDriverData = buf;
    esc.PrivateDriverDataSize = bytes;
    auto *header = static_cast<SUNXI_NPU_ESCAPE_HEADER *>(buf);
    header->Status = static_cast<uint32_t>(STATUS_UNSUCCESSFUL);
    const ULONG op = header->Op;
    const NTSTATUS transport = h->Kmt.Escape(&esc);
    if (transport != STATUS_SUCCESS) return transport;
    if (header->Magic != SUNXI_NPU_ESCAPE_MAGIC || header->Version != SUNXI_NPU_UAPI_VERSION ||
        header->Op != op || header->PayloadBytes != bytes - sizeof(*header)) {
        return STATUS_DATA_ERROR;
    }
    return static_cast<NTSTATUS>(header->Status);
}

extern "C" {

SUNXI_EP_API bool SunxiNpuEpGetPluginInfo(SUNXI_NPU_EP_PLUGIN_INFO *outInfo)
{
    if (!outInfo) return false;
    outInfo->ApiVersion = SUNXI_NPU_EP_API_VERSION;
    outInfo->EpName = SUNXI_NPU_EP_NAME;
    outInfo->VendorName = SUNXI_NPU_EP_VENDOR;
    outInfo->SupportedOpMask = 0u;

    SUNXI_NPU_EP_HANDLE h = nullptr;
    if (SunxiNpuEpOpen(&h) == 0 && h) {
        outInfo->McdmAvailable = true;
        if (h->Priv.Capabilities & SUNXI_NPU_CAP_QCONV3)
            outInfo->SupportedOpMask = (1u << SunxiEpOpConv2d) | (1u << SunxiEpOpQLinearConv) | (1u << SunxiEpOpMatMul) |
                (1u << SunxiEpOpGemm) | (1u << SunxiEpOpMaxPool2d) | (1u << SunxiEpOpAvgPool2d) |
                (1u << SunxiEpOpRelu) | (1u << SunxiEpOpClip) | (1u << SunxiEpOpAdd) | (1u << SunxiEpOpMul) | (1u << SunxiEpOpSub);
        if (h->Priv.Capabilities & SUNXI_NPU_CAP_NBG_GRAPH)
            outInfo->SupportedOpMask |= 1u << SunxiEpOpVipNbg;
        SunxiNpuEpClose(h);
    } else {
        outInfo->McdmAvailable = false;
    }
    return true;
}

static int OpenAdapter(const uint64_t *target, SUNXI_NPU_EP_HANDLE *outHandle)
{
    if (!outHandle) return -1;
    *outHandle = nullptr;

    KmtApi kmt;
    if (!LoadKmtApi(&kmt)) return -2;

    D3DKMT_ENUMADAPTERS3 e3 = {};
    e3.Filter.IncludeComputeOnly = 1u;
    NTSTATUS st = kmt.EnumAdapters3(&e3);
    if (st < 0 || e3.NumAdapters == 0u) return -3;

    auto *adapters = static_cast<D3DKMT_ADAPTERINFO *>(calloc(e3.NumAdapters, sizeof(D3DKMT_ADAPTERINFO)));
    if (!adapters) return -4;

    e3.pAdapters = adapters;
    st = kmt.EnumAdapters3(&e3);
    if (st < 0) {
        free(adapters);
        return -5;
    }

    D3DKMT_HANDLE foundAdapter = 0u;
    LUID foundLuid = {};
    bool ambiguous = false;
    SUNXI_NPU_ADAPTER_PRIVATE_DATA foundPriv = {};

    for (UINT i = 0u; i < e3.NumAdapters; ++i) {
        SUNXI_NPU_ADAPTER_PRIVATE_DATA priv = {};
        D3DKMT_QUERYADAPTERINFO q = {};
        q.hAdapter = adapters[i].hAdapter;
        q.Type = KMTQAITYPE_UMDRIVERPRIVATE;
        q.pPrivateDriverData = &priv;
        q.PrivateDriverDataSize = sizeof(priv);

        const LUID id = adapters[i].AdapterLuid;
        const uint64_t key = (uint64_t(uint32_t(id.HighPart)) << 32) | id.LowPart;
        if ((!target || key == *target) && IsVipAdapter(kmt, adapters[i].hAdapter) &&
            kmt.QueryAdapterInfo(&q) >= 0 &&
            priv.Magic == SUNXI_NPU_UAPI_MAGIC &&
            priv.Version == SUNXI_NPU_UAPI_VERSION && priv.ChipId &&
            priv.ChipRev && priv.CustomerId && priv.NodeCount == 1u) {
            if (!foundAdapter) {
                foundAdapter = adapters[i].hAdapter;
                foundLuid = id;
                foundPriv = priv;
                continue;
            }
            ambiguous = true;
        }
        D3DKMT_CLOSEADAPTER ca = { adapters[i].hAdapter };
        (void)kmt.CloseAdapter(&ca);
    }
    free(adapters);

    if (foundAdapter == 0u) return -6;
    if (ambiguous) {
        D3DKMT_CLOSEADAPTER ca = { foundAdapter };
        (void)kmt.CloseAdapter(&ca);
        return -9;
    }

    D3DKMT_CREATEDEVICE cd = {};
    cd.hAdapter = foundAdapter;
    st = kmt.CreateDevice(&cd);
    if (st < 0) {
        D3DKMT_CLOSEADAPTER ca = { foundAdapter };
        (void)kmt.CloseAdapter(&ca);
        return -7;
    }

    auto *h = new (std::nothrow) _SUNXI_NPU_EP_HANDLE{};
    if (!h) {
        D3DKMT_DESTROYDEVICE dd = { cd.hDevice };
        D3DKMT_CLOSEADAPTER ca = { foundAdapter };
        (void)kmt.DestroyDevice(&dd);
        (void)kmt.CloseAdapter(&ca);
        return -8;
    }

    h->Kmt = kmt;
    h->Adapter = foundAdapter;
    h->Device = cd.hDevice;
    h->AdapterLuid = foundLuid;
    h->Priv = foundPriv;
    *outHandle = h;
    return 0;
}

SUNXI_EP_API int SunxiNpuEpOpen(SUNXI_NPU_EP_HANDLE *outHandle)
{
    return OpenAdapter(nullptr, outHandle);
}

SUNXI_EP_API int SunxiNpuEpOpenByLuid(uint64_t luid, SUNXI_NPU_EP_HANDLE *outHandle)
{
    return OpenAdapter(&luid, outHandle);
}

SUNXI_EP_API void SunxiNpuEpClose(SUNXI_NPU_EP_HANDLE handle)
{
    if (!handle) return;
    if (handle->Device) {
        D3DKMT_DESTROYDEVICE dd = { handle->Device };
        (void)handle->Kmt.DestroyDevice(&dd);
    }
    if (handle->Adapter) {
        D3DKMT_CLOSEADAPTER ca = { handle->Adapter };
        (void)handle->Kmt.CloseAdapter(&ca);
    }
    delete handle;
}

SUNXI_EP_API int SunxiNpuEpQueryDeviceInfo(SUNXI_NPU_EP_HANDLE handle, SUNXI_NPU_EP_DEVICE_INFO *outInfo)
{
    if (!handle || !outInfo) return -1;
    *outInfo = {};
    SUNXI_NPU_ESCAPE_CHIP_INFO esc = {};
    esc.Header.Magic = SUNXI_NPU_ESCAPE_MAGIC;
    esc.Header.Version = SUNXI_NPU_UAPI_VERSION;
    esc.Header.Op = SunxiNpuEscQueryChip;
    esc.Header.PayloadBytes = sizeof(esc) - sizeof(esc.Header);

    NTSTATUS st = InvokeEscape(handle, &esc, sizeof(esc));
    if (st != STATUS_SUCCESS) return -2;
    if (esc.ChipId != handle->Priv.ChipId || esc.ChipRev != handle->Priv.ChipRev ||
        esc.CustomerId != handle->Priv.CustomerId) return -3;

    outInfo->AdapterLuidLow = handle->AdapterLuid.LowPart;
    outInfo->AdapterLuidHigh = handle->AdapterLuid.HighPart;
    outInfo->ChipId = esc.ChipId;
    outInfo->ChipRev = esc.ChipRev;
    outInfo->ProductId = esc.ProductId;
    outInfo->CustomerId = esc.CustomerId;
    outInfo->Capabilities = esc.Capabilities;
    outInfo->IsIdle = esc.IsIdle;
    outInfo->JobsSubmitted = esc.JobsSubmitted;
    outInfo->JobsCompleted = esc.JobsCompleted;
    outInfo->FaultCount = esc.FaultCount;
    return 0;
}

SUNXI_EP_API int SunxiNpuEpPingHardware(SUNXI_NPU_EP_HANDLE handle, uint32_t *outEventId, uint32_t *outIrqStatus)
{
    if (outEventId) *outEventId = 0u;
    if (outIrqStatus) *outIrqStatus = 0u;
    if (!handle) return -1;
    if (!(handle->Priv.Capabilities & SUNXI_NPU_CAP_FE_PING)) return SUNXI_EP_UNSUPPORTED;
    SUNXI_NPU_ESCAPE_PING esc = {};
    esc.Header.Magic = SUNXI_NPU_ESCAPE_MAGIC;
    esc.Header.Version = SUNXI_NPU_UAPI_VERSION;
    esc.Header.Op = SunxiNpuEscPingFe;
    esc.Header.PayloadBytes = sizeof(esc) - sizeof(esc.Header);

    NTSTATUS st = InvokeEscape(handle, &esc, sizeof(esc));
    if (st != STATUS_SUCCESS) return -2;
    if (esc.EventId >= 30u || esc.IrqStatus != (1u << esc.EventId)) return -3;
    if (outEventId) *outEventId = esc.EventId;
    if (outIrqStatus) *outIrqStatus = esc.IrqStatus;
    return 0;
}

} // extern "C"

static uint64_t NextTileRequestId(SUNXI_NPU_EP_HANDLE h)
{
    return static_cast<uint64_t>(InterlockedIncrement64(&h->RequestId));
}

#include "tile_transport.inl"

extern "C" {

SUNXI_EP_API int SunxiNpuEpQueryClock(SUNXI_NPU_EP_HANDLE handle, SUNXI_NPU_ESCAPE_CLOCK *out)
{
    if (!handle || !out) return -1;
    *out = {};
    if (!(handle->Priv.Capabilities & SUNXI_NPU_CAP_CLOCK_STATUS)) return SUNXI_EP_UNSUPPORTED;
    SUNXI_NPU_ESCAPE_CLOCK reply = {};
    reply.Header.Magic = SUNXI_NPU_ESCAPE_MAGIC;
    reply.Header.Version = SUNXI_NPU_UAPI_VERSION;
    reply.Header.Op = SunxiNpuEscClockStatus;
    reply.Header.PayloadBytes = sizeof(reply) - sizeof(reply.Header);
    if (InvokeEscape(handle,&reply,sizeof(reply)) != STATUS_SUCCESS) return -2;
    if (!reply.HandoffHz || reply.Reserved || reply.Scale > 127u) return -3;
    *out = reply;
    return 0;
}

SUNXI_EP_API int SunxiNpuEpQueryClockTrace(SUNXI_NPU_EP_HANDLE handle, SUNXI_NPU_ESCAPE_CLOCK_TRACE *out)
{
    if (!handle || !out) return -1;
    *out = {};
    if (!(handle->Priv.Capabilities & SUNXI_NPU_CAP_CLOCK_TRACE)) return SUNXI_EP_UNSUPPORTED;
    SUNXI_NPU_ESCAPE_CLOCK_TRACE reply = {};
    auto &s = reply.Status;
    s.Header.Magic = SUNXI_NPU_ESCAPE_MAGIC;
    s.Header.Version = SUNXI_NPU_UAPI_VERSION;
    s.Header.Op = SunxiNpuEscClockStatus;
    s.Header.PayloadBytes = sizeof(reply) - sizeof(s.Header);
    if (InvokeEscape(handle,&reply,sizeof(reply)) != STATUS_SUCCESS) return -2;
    if (!s.HandoffHz || s.Reserved || s.Scale > 127u) return -3;
    if (s.Flags & SUNXI_NPU_CLOCK_PEP) {
        // A transition that has not yet happened has no readback.
        if ((reply.IdleScale && reply.IdleScale != s.HandoffHz) ||
            (reply.RestoreScale && reply.RestoreScale <= s.HandoffHz)) return -3;
    } else if (reply.IdleScale > 127u || reply.RestoreScale > 127u) return -3;
    *out = reply;
    return 0;
}

SUNXI_EP_API int SunxiNpuEpQueryMemory(SUNXI_NPU_EP_HANDLE handle, SUNXI_NPU_MEMORY_INFO *out)
{
    if (!handle || !out) return -1;
    *out = {};
    if (!(handle->Priv.Capabilities & SUNXI_NPU_CAP_MEMORY)) return SUNXI_EP_UNSUPPORTED;
    SUNXI_NPU_ESCAPE_MEMORY p = {};
    p.Header.Magic = SUNXI_NPU_ESCAPE_MAGIC;
    p.Header.Version = SUNXI_NPU_UAPI_VERSION;
    p.Header.Op = SunxiNpuEscMemory;
    p.Header.PayloadBytes = sizeof(p)-sizeof(p.Header);
    if (InvokeEscape(handle,&p,sizeof(p)) != STATUS_SUCCESS || p.Info.Reserved) return -2;
    *out = p.Info;
    return 0;
}

SUNXI_EP_API int SunxiNpuEpQueryHealth(SUNXI_NPU_EP_HANDLE handle, SUNXI_NPU_ESCAPE_HEALTH *out)
{
    if (!handle || !out) return -1;
    *out = {};
    if (!(handle->Priv.Capabilities & SUNXI_NPU_CAP_HEALTH)) return SUNXI_EP_UNSUPPORTED;
    SUNXI_NPU_ESCAPE_HEALTH p = {};
    p.Header.Magic = SUNXI_NPU_ESCAPE_MAGIC;
    p.Header.Version = SUNXI_NPU_UAPI_VERSION;
    p.Header.Op = SunxiNpuEscHealth;
    p.Header.PayloadBytes = sizeof(p)-sizeof(p.Header);
    if (InvokeEscape(handle,&p,sizeof(p)) != STATUS_SUCCESS) return -2;
    if (p.Reserved || p.Completed > p.Submitted) return -3;
    *out = p;
    return 0;
}

SUNXI_EP_API int SunxiNpuEpQueryFault(SUNXI_NPU_EP_HANDLE handle, SUNXI_NPU_ESCAPE_FAULT_DIAG *out)
{
    if (!handle || !out) return -1;
    *out = {};
    out->Header.Magic = SUNXI_NPU_ESCAPE_MAGIC;
    out->Header.Version = SUNXI_NPU_UAPI_VERSION;
    out->Header.Op = SunxiNpuEscFaultDiag;
    out->Header.PayloadBytes = sizeof(*out) - sizeof(out->Header);
    return InvokeEscape(handle, out, sizeof(*out)) == STATUS_SUCCESS ? 0 : -2;
}

SUNXI_EP_API int SunxiNpuEpSubmitFeStream(
    SUNXI_NPU_EP_HANDLE handle,
    const uint32_t *cmdDwords,
    uint32_t dwordCount,
    uint32_t *outEventId)
{
    if (outEventId) *outEventId = 0u;
    if (!handle || !cmdDwords || !dwordCount) return -1;
    return SUNXI_EP_UNSUPPORTED;
}

#include "nbg_transport.inl"

SUNXI_EP_API int SunxiNpuEpSubmitNbg(
    SUNXI_NPU_EP_HANDLE handle,
    const uint8_t *nbgBlob,
    size_t nbgBytes,
    uint32_t *outEventId)
{
    if (outEventId) *outEventId = 0u;
    if (!handle || !nbgBlob || !nbgBytes) return -1;
    // A parsed NBG header is insufficient to bind a graph and its tensors.
    return SUNXI_EP_UNSUPPORTED;
}

SUNXI_EP_API int SunxiNpuEpRunConv2dFp32(
    SUNXI_NPU_EP_HANDLE handle,
    const SUNXI_EP_CONV2D_PARAMS *params,
    const float *input,
    const float *weights,
    const float *bias,
    float *output)
{
    if (!handle) return SunxiEpExecConv2dFp32(params, input, weights, bias, output) ? 0 : -1;
    if (!(handle->Priv.Capabilities & SUNXI_NPU_CAP_QCONV3)) return SUNXI_EP_UNSUPPORTED;
    return sunxi::NativeFloatConv(handle,params,input,weights,bias,output,false);
}

SUNXI_EP_API int SunxiNpuEpRunConv2dFp16(SUNXI_NPU_EP_HANDLE handle,
    const SUNXI_EP_CONV2D_PARAMS *params, const uint16_t *input, const uint16_t *weights,
    const uint16_t *bias, uint16_t *output)
{
    if (!handle) return -1;
    if (!(handle->Priv.Capabilities & SUNXI_NPU_CAP_QCONV3)) return SUNXI_EP_UNSUPPORTED;
    return sunxi::NativeFloatConv(handle,params,input,weights,bias,output,true);
}

SUNXI_EP_API int SunxiNpuEpRunGemmFp32(
    SUNXI_NPU_EP_HANDLE handle,
    const SUNXI_EP_GEMM_PARAMS *params,
    const float *a,
    const float *b,
    const float *c,
    float *y)
{
    if (!handle) return SunxiEpExecGemmFp32(params, a, b, c, y) ? 0 : -1;
    if (!(handle->Priv.Capabilities & SUNXI_NPU_CAP_QCONV3)) return SUNXI_EP_UNSUPPORTED;
    if (!params || !a || !b || !y || !params->M || !params->N || !params->K ||
        size_t(params->M) * params->N > sunxi::MaxTensorBytes / sizeof(float) ||
        size_t(params->M) * params->K > sunxi::MaxTensorBytes / sizeof(float) ||
        size_t(params->N) * params->K > sunxi::MaxTensorBytes / sizeof(float)) return -1;
    sunxi::Matrix op = {};
    op.rows = op.biasRows = params->M;
    op.cols = op.biasCols = params->N;
    op.depth = params->K;
    op.transposeA = params->TransA;
    op.transposeB = params->TransB;
    op.alpha = params->Alpha;
    op.beta = params->Beta;
    if (!op.multiply(handle, a, b, c, y)) return -2;
    if (params->FuseRelu)
        for (size_t i = 0; i < size_t(op.rows) * op.cols; ++i)
            if (y[i] < 0) y[i] = 0;
    return 0;
}

} // extern "C"

BOOL WINAPI DllMain(HINSTANCE, DWORD, LPVOID)
{
    return TRUE;
}
