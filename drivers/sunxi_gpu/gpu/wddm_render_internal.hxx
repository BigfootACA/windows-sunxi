/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include "../dod/adapter.hxx"
#include "wddm_render_ddi.hxx"
#include "sunxi_wddm_alloc_priv.h"
#include "pvr_mmu.h"
#include "wddm_pte_track.hxx"
#include "gpu_log.hxx"
#include "gpu_thermal.hxx"

extern volatile LONG g_GdiAccelActive;

namespace sunxi_wddm {

constexpr ULONG kWddmPoolTag               = 'rWxS';
constexpr ULONG kWddmAllocMagic            = 0x57414C43u; /* 'WALC' */
constexpr ULONG kWddmCtxMagic              = 0x57435458u; /* 'WCTX' */
constexpr ULONG kWddmHwCtxMagic            = 0x57484358u; /* 'WHCX' */
constexpr ULONG kWddmHwQueueMagic          = 0x57485155u; /* 'WHQU' */
constexpr ULONG kWddmNativeFenceMagic      = 0x574E4647u; /* 'WNFG' */
constexpr ULONG kWddmLocalNativeFenceMagic = 0x574E464Cu; /* 'WNFL' */
constexpr ULONG kHwqSignalPrivMagic        = 0x53465148u; /* 'HQFS' */
constexpr ULONG kWddmLocalVramSegId        = 1u;
constexpr SIZE_T kWddmApertureBytes        = 1024ULL * 1024ULL * 1024ULL;
constexpr ULONG kWddmEngineNodeCount       = 6u; /* Node 0=3D(GEOM/FRAG), 1=Compute(CDM), 2=Copy(TQ3D/TDM), 3=VideoDecode(VE), 4=VideoProcessing(VP/DI), 5=VideoEncode(VE2) */
constexpr ULONG kWddmDmaBufBytes           = 64u * 1024u;
constexpr ULONG kWddmTraceRingSize         = 32u;
constexpr ULONG kMpoMaxPlanes              = 3u;
constexpr ULONG kMpoTraceCount             = 64u;
constexpr ULONG kTrackPrivMagic            = 0x506B7254u; /* 'TrkP' in the DMA buffer private data */
constexpr ULONG kPresentBltMagic           = 0x4C425853u; /* 'SXBL' */
constexpr ULONG kPresentZcMagic            = 'tZxS';      /* PresentBltCmd::Magic of a deferred job: WddmPatch leaves it */
constexpr ULONG kZcPrivMagic               = 'pZxS';
constexpr ULONG kZcJobs                    = 64u;         /* presents and GDI command batches (WddmRenderKm) */
constexpr ULONG kZcAsync                   = 64u;
constexpr ULONG kZcGpuWaitMs               = 500u;
constexpr ULONG kZcJobRects                = 16u;         /* dirty rectangles kept per job */
constexpr D3DDDIFORMAT kFmtNv12            = static_cast<D3DDDIFORMAT>(0x3231564Eu); /* MAKEFOURCC('N','V','1','2') */

enum { kDdiPresent, kDdiSubmit, kDdiPatch, kDdiPaging, kDdiRender, kDdiEscape, kDdiCount };

struct WddmTraceEntry {
    ULONG Kind;    /* 0=Submit, 1=Preempt, 2=ResetEngine */
    ULONG Node;
    ULONG Engine;
    ULONG FenceId;
    ULONG AuxFence;
    ULONG Flags;
};

struct MpoLayerState {
    bool Enabled;
    bool Seen;
    ULONGLONG PresentId;
    DE352_PLANE_DESC Desc;
};

struct MpoTraceEntry {
    ULONG Seq;
    ULONG Op;       /* 1=SetAddrMpo3, 2=VsyncMpo2, 3=CtrlInt, 4=SetAddrNonMpo, 5=CheckMpo3 */
    ULONG A;
    ULONG B;
    ULONGLONG P0;
    ULONGLONG P1;
};

struct WddmProcess {
    Adapter *Owner;
    HANDLE DxgkProcess;
    ULONG Flags;
};

struct WddmDevice {
    Adapter *Owner;
    HANDLE DxgkDevice;
    WddmProcess *Process;
    ULONG Flags;
    bool Gdi;   /* has a GDI context: the kernel's own device for GDI hardware acceleration */
};

struct WddmContext {
    ULONG Magic;
    WddmDevice *Device;
    HANDLE OwnerPid;
    ULONG NodeOrdinal;
    ULONG EngineAffinity;
    ULONG Flags;
    D3DGPU_PHYSICAL_ADDRESS RootPageTable;
    UINT RootEntries;
    INT SchedulingPriority;
    INT InProcessPriority;
    bool IsVidSchSubmit;
};

struct WddmHwContext : WddmContext {
    HANDLE DxgkHwContext;
    UINT PriorityBand;
    INT RealtimePriority;
    UINT64 Quantum;
    UINT64 GracePeriod;
    UINT64 SuspendFence;
    UINT64 SwitchFence;
    bool Suspended;
};

struct WddmHwQueue {
    ULONG Magic;
    WddmHwContext *HwContext;
    HANDLE DxgkHwQueue;
    ULONG Flags;
    VOID *ProgressFenceCpuRo;
    D3DGPU_VIRTUAL_ADDRESS ProgressFenceGpuVa;
    HANDLE NativeProgressFence;
    volatile LONG64 LastProgressFence;
    VOID *LogBufferCpuVa;
    UINT LogBufferEntries;
};

struct HwqSignalPriv {
    ULONG Magic;
    VOID *CpuVa;
    UINT64 Value;
};

struct WddmNativeFence {
    ULONG Magic;
    Adapter *Owner;
    HANDLE DxgkGlobalHandle;
    ULONG Type;
    volatile LONG64 CurrentValue;
    volatile LONG64 MonitoredValue;
    volatile LONG64 *CurrentCpuVa;
    volatile LONG64 *MonitoredCpuVa;
    volatile LONG OpenCount;
};

struct WddmLocalNativeFence {
    ULONG Magic;
    WddmNativeFence *Global;
    HANDLE DxgkLocalHandle;
    WddmDevice *Device;
    D3DGPU_VIRTUAL_ADDRESS CurrentGpuVa;
    D3DGPU_VIRTUAL_ADDRESS MonitoredGpuVa;
};

struct WddmAllocation {
    ULONG Magic;
    ULONG Flags;
    ULONG Width;
    ULONG Height;
    ULONG Pitch;
    ULONG VidPnSourceId;
    D3DDDIFORMAT Format;
    SIZE_T SizeBytes;
    ULONG SegmentId;
    PHYSICAL_ADDRESS SegmentAddr;
    PMDL ApertureMdl;
    SIZE_T ApertureMdlOffsetBytes;
    UINT64 ShareToken;   /* SUNXI_WDDM_ALLOC_PRIV::share_token, 0 = none */
    /* g_SunxiZeroCopy: the aperture pages at an IOVA for G2D presents into
     * this allocation, kept while ApertureMdl / its offset stay the same. */
    ULONG ZcIova;
    ULONG ZcIovaPages;
    PMDL ZcIovaMdl;
    SIZE_T ZcIovaOff;
    /* GPU-written presents (SUNXI_WDDM_SHARE_ESC_GPUDST): the token its aperture
     * pages are offered under (SunxiGpuBoExportForeign) and the placement they
     * came from; 0 = not offered. Under g_ShareLock. */
    UINT64 GpuDstToken;
    PMDL GpuDstMdl;
    SIZE_T GpuDstOff;
    UINT64 ScanoutKey;  /* the same field with SUNXI_WDDM_ALLOC_SCANOUT_KEY: names the primary in g_Scanout, 0 = none */
    ULONG GdiType;      /* SUNXI_WDDM_ALLOC_GDI: its D3DKMDT_GDISURFACETYPE */
    /* GpuMmu (WDDM 2.x) leaf-PTE captured backing pages for standard/redirection
     * surfaces when dxgmms2 uses UPDATE_PAGE_TABLE instead of MAP_APERTURE_SEGMENT. */
    PPFN_NUMBER PtePfns;
    PteTrack PtePass;   /* which mapping's updates PtePfns comes from (std allocations) */
    ULONG PteTotalPages;
    ULONG PteValidPages;
    PMDL PteMdl;
    PVOID PteVa;
    bool PteCacheCoherent;
    /* Mesa VidMm-backed BO (SUNXI_WDDM_ALLOC_MESA_BO): owning PID & attached SUNXI_GPU_BO handle. */
    HANDLE MesaOwnerPid;
    ULONG MesaBoHandle;
    WddmAllocation *MesaNext;   /* the next one in its MesaVidMm chain */
};

struct ShareEntry {
    LIST_ENTRY Link;
    UINT64 Token;
    ULONG RowBytes;
    ULONG Height;
    ULONG Generation;
    SIZE_T Bytes;
    UCHAR *Pixels;
    bool AllocNewer;    /* a present blt or fill wrote the allocation after the last publish */
    PEPROCESS OwnerProc; /* referenced */
    ULONGLONG LastRead; /* KeQueryInterruptTime of last ShareRead, 0 if never read */
};

struct TrackPriv {
    ULONG Magic;          /* kTrackPrivMagic; kept, so a preempted packet is held again when resubmitted */
    ULONG Flags;
    ULONGLONG GpuSeq;
};

struct PresentBltCmd {
    ULONG Magic;
    ULONG RectCount;
    RECT SrcRect;
    RECT DstRect;
    ULONG SrcAddr;
    ULONG DstAddr;
};

struct PresentBltPriv {
    ULONG Magic;
    ULONG Done;
    WddmAllocation *Src;
    WddmAllocation *Dst;
    RECT SrcRect;
    RECT DstRect;
};
static_assert(sizeof(PresentBltPriv) <= 64u, "fits DmaBufferPrivateDataSize");

struct ZcPresentPriv {
    ULONG Magic;
    ULONG Job;
};
static_assert(sizeof(ZcPresentPriv) <= sizeof(PresentBltPriv), "fits DmaBufferPrivateDataSize");

struct ZcAsync {
    UINT64 Token;
    ULONGLONG WaitSeq;      /* the GPU sequence of the frame about to be presented, 0 = none given */
    ULONGLONG PublishSeq;   /* cross-process flip-model producer GPU fence (pitch 3 publish / pitch 4 query) */
    volatile LONG Pending;  /* jobs queued from this token, not done */
    bool On;                /* the last QUERY asked for a pipelined present (pitch 1 or 2) */
    bool GpuWrote;          /* pitch 2: the GPU drew the frame into target GpuDstId */
    ULONG GpuDstId;
    WddmAllocation *LastDst;   /* where its last present blt went (cleared when that allocation goes) */
    RECT LastSrcRect, LastDstRect;   /* that present's rectangles */
    RECT GpuDstRect;                 /* where the GPU-written target was offered to take the frame */
};

struct GdiBatch;

/* Shared state defined in wddm_render_ddi.cxx */
extern WCHAR g_WddmServiceRegPath[256];
extern PDXGKDDI_QUERYADAPTERINFO g_DodQueryAdapterInfo;
extern PDXGKDDI_SET_POWER_STATE g_DodSetPowerState;
extern bool g_WddmV2;
extern volatile LONG g_StatFlipCopySlots;
extern volatile LONG g_NoAdapterFences[kWddmEngineNodeCount];
extern volatile LONG g_WddmNodeSubmitCount[kWddmEngineNodeCount];
extern volatile LONG g_WddmNodePreemptCount[kWddmEngineNodeCount];
extern volatile LONG g_WddmTraceWriteIdx;
extern WddmTraceEntry g_WddmTraceRing[kWddmTraceRingSize];
extern volatile LONG g_LogSetAddrCount;
extern volatile LONG64 g_WddmFlipAddr[DOD_MAX_SOURCES];
extern volatile LONG g_WddmFlipAddrValid[DOD_MAX_SOURCES];
extern ULONG g_DriverCapsDiag;
extern bool g_Wddm22Active;
extern DXGK_WDDMVERSION g_ActiveWddmVersion;
extern ULONG g_ActiveDdiVersion;
extern volatile LONG g_VsyncSourceMask;
extern volatile LONG g_VsyncTypeMask[4];
extern volatile LONG g_MpoFlipPending[DOD_MAX_SOURCES];
extern volatile LONG g_NonMpoFlipPending[DOD_MAX_SOURCES];
extern volatile LONG g_StatCtrlInt3Calls;
extern volatile LONG g_StatDiagInfoCalls;
extern volatile LONG g_StatDbgInfo2Calls;
extern volatile LONG g_StatCtxPrioCalls;
extern volatile LONG g_StatFeatureQueries;
extern volatile LONG g_StatFeatureHwSchQueries;
extern volatile LONG g_StatFeatureNfQueries;
extern volatile LONG g_StatHwCtxCreated;
extern volatile LONG g_StatHwCtxActive;
extern volatile LONG g_StatHwQueueCreated;
extern volatile LONG g_StatHwQueueActive;
extern volatile LONG g_StatSuspendCtxCalls;
extern volatile LONG g_StatPriorityBandCalls;
extern volatile LONG g_StatSchedPropCalls;
extern volatile LONG g_StatResetHwEngineCalls;
extern volatile LONG g_StatNfCreated;
extern volatile LONG g_StatNfActive;
extern volatile LONG g_StatNfOpened;
extern volatile LONG64 g_StatHwqSubmits;
extern volatile LONG64 g_StatHwqPresents;
extern volatile LONG64 g_StatHwqSignals;
extern volatile LONG64 g_StatNfMonitoredUpdates;
extern volatile LONG64 g_StatNfCpuCurrentUpdates;
extern volatile LONG64 g_StatNfInterruptsSignaled;
extern bool g_OsHwSchEnabled;
extern bool g_OsNativeFenceEnabled;
extern volatile LONG g_StatMpoCapsCalls;
extern ULONG g_LastMpoRejectCode;
extern ULONG g_LastMpoRejectAux;
extern MpoLayerState g_MpoLayers[DOD_MAX_SOURCES][kMpoMaxPlanes];
extern MpoTraceEntry g_MpoTrace[kMpoTraceCount];
extern volatile LONG g_MpoTraceSeq;
extern volatile LONG g_MpoActive[DOD_MAX_SOURCES];
extern volatile LONG g_VsyncMpo2Enabled;
extern volatile LONG g_StatMpoChecks;
extern volatile LONG g_StatMpoCheckYes;
extern volatile LONG g_StatMpoCheckNo;
extern volatile LONG g_StatMpoFlips;
extern volatile LONG g_StatMpoMultiFlips;
extern volatile LONG g_LogMpoCheck;
extern volatile LONG g_LogMpoFlip;
extern volatile LONG64 g_LogVsyncAddr;
extern volatile LONG g_LogSetAddrDbg;
extern volatile LONG g_LogVsyncDbg;
extern volatile LONG g_LogApertureWarn;
extern volatile LONG g_WddmFlipCopies;
extern volatile LONG g_StatFlips;
extern volatile LONG64 g_StatFlipCopyTicks;
extern volatile LONG g_StatFlipCopies;
extern volatile LONG g_StatVsyncs;
extern volatile LONG g_StatPresentFlip;
extern volatile LONG g_StatPresentBlt;
extern volatile LONG g_StatPresentOther;
extern volatile LONG64 g_StatLastAt;
extern volatile LONG g_LogOpenAllocDbg;
extern bool g_VramFromFirmware;
extern volatile LONG g_LogPresentCount;
extern volatile LONG g_LogPagingCount;
extern volatile LONG g_LogCtrlIntCount;
extern volatile LONG g_LogSubmitCount;
extern volatile LONG g_LogPreemptCount;

/* Shared state defined in other modules */
extern volatile LONG g_GdiSurfaceFull;
extern volatile LONG g_ScanoutReaders;
extern Adapter *volatile g_ScanoutAdapter;
extern volatile LONG g_StatFlipDirect;
extern volatile LONG g_StatFlipDirectTfbd;
extern FAST_MUTEX g_ShareLock;
extern SIZE_T g_ShareBytes;
extern volatile LONG g_LogShareDbg;
extern bool g_ShareInit;
extern volatile LONG g_WddmInReset;
extern volatile LONG64 g_ZcBarrier[kWddmEngineNodeCount];
extern ZcAsync g_ZcAsync[kZcAsync];
extern volatile LONG64 g_GpuDstStat[3];
extern volatile LONG64 g_VidSchBarrier[kWddmEngineNodeCount];
extern volatile LONG g_VidSchInit;
extern volatile LONG g_VidSchPending;
extern volatile LONG g_VidSchActiveContexts;
extern volatile LONG64 g_VidSchSubmitted[kWddmEngineNodeCount];
extern volatile LONG64 g_VidSchCompleted[kWddmEngineNodeCount];
extern volatile LONG64 g_VidSchFailed[kWddmEngineNodeCount];
extern volatile LONG64 g_VidSchDrops;
extern volatile LONG64 g_VidSchWaitUs;
extern volatile LONG64 g_DdiUs[kDdiCount];
extern volatile LONG g_DdiCalls[kDdiCount];

/* Inline helpers */
inline bool GpuMmuActive() { return g_WddmV2 && g_SunxiWddmGpuMmu != 0u; }
inline bool MpoActive() { return g_WddmV2 && g_SunxiWddmGpuMmu >= 2u && g_SunxiWddmMpo != 0u; }

inline bool HasLocalVramSegment(const Adapter *a)
{
    return !g_WddmV2 && a && a->VramVa && a->VramBytes > 0u;
}

inline ULONG ApertureSegmentId(const Adapter *a)
{
    return HasLocalVramSegment(a) ? 2u : 1u;
}

inline volatile LONG *FenceSub(Adapter *a) { return a ? a->NodeLastSubmitted : g_NoAdapterFences; }
inline volatile LONG *FenceDone(Adapter *a) { return a ? a->NodeLastCompleted : g_NoAdapterFences; }

inline bool HagsActive()
{
    return GpuMmuActive() && (g_ActiveWddmVersion >= DXGKDDI_WDDMv2_7) && (g_SunxiHags != 0u);
}

inline bool NativeFenceActive()
{
    return GpuMmuActive() && (g_ActiveWddmVersion >= DXGKDDI_WDDMv3_1) && (g_SunxiNativeFence != 0u);
}

inline VOID MpoTraceRecord(ULONG op, ULONG a, ULONG b, ULONGLONG p0, ULONGLONG p1)
{
    const ULONG seq = static_cast<ULONG>(InterlockedIncrement(&g_MpoTraceSeq));
    MpoTraceEntry &e = g_MpoTrace[(seq - 1u) & (kMpoTraceCount - 1u)];
    e.Seq = seq;
    e.Op = op;
    e.A = a;
    e.B = b;
    e.P0 = p0;
    e.P1 = p1;
}

inline VOID HwqAdvanceFenceCpuVa(VOID *cpuVa, UINT64 newVal)
{
    if (!cpuVa || newVal == 0ULL) return;
    auto *slot = static_cast<volatile LONG64 *>(cpuVa);
    for (;;) {
        const LONG64 cur = InterlockedCompareExchange64(slot, 0LL, 0LL);
        if (static_cast<UINT64>(cur) >= newVal) break;
        if (InterlockedCompareExchange64(slot, static_cast<LONG64>(newVal), cur) == cur) break;
    }
    KeMemoryBarrier();
}

inline LONG64 PackFenceBarrier(ULONG barrier, ULONG prevFence)
{
    return barrier ? static_cast<LONG64>((static_cast<ULONGLONG>(prevFence) << 32) | barrier) : 0LL;
}

inline bool RectEq(const RECT &x, const RECT &y)
{
    return x.left == y.left && x.top == y.top && x.right == y.right && x.bottom == y.bottom;
}

inline SIZE_T WddmAllocTotalBytes(const WddmAllocation *alloc)
{
    if (!alloc) return 0u;
    if (alloc->Format == kFmtNv12) {
        return static_cast<SIZE_T>(alloc->Pitch) * (static_cast<SIZE_T>(alloc->Height) * 3u / 2u);
    }
    return static_cast<SIZE_T>(alloc->Pitch) * alloc->Height;
}

struct DdiTimer {
    ULONG Kind;
    LONGLONG T0;
    explicit DdiTimer(ULONG kind) : Kind(kind), T0(KeQueryPerformanceCounter(nullptr).QuadPart) {}
    ~DdiTimer()
    {
        LARGE_INTEGER f = {};
        const LONGLONG t1 = KeQueryPerformanceCounter(&f).QuadPart;
        if (f.QuadPart) InterlockedAdd64(&g_DdiUs[Kind], (t1 - T0) * 1000000 / f.QuadPart);
        InterlockedIncrement(&g_DdiCalls[Kind]);
    }
};

/* wddm_render_ddi.cxx */
VOID RecordWddmTrace(ULONG kind, ULONG node, ULONG engine, ULONG fenceId, ULONG auxFence, ULONG flags);
VOID DumpWddmAndGpuDiag(Adapter *a, const char *reason, ULONG extraNode);

/* wddm_share_scanout.cxx */
ULONG GdiBytesPerPixel(D3DDDIFORMAT f);
VOID GdiSurfaceAdd(WddmAllocation *alloc);
VOID GdiSurfaceRemove(WddmAllocation *alloc);
WddmAllocation *GdiSurfaceFind(UINT64 token);
VOID MesaVidMmAddLocked(UINT64 token, WddmAllocation *alloc);
VOID MesaVidMmRemoveLocked(WddmAllocation *alloc);
WddmAllocation *MesaVidMmFindLocked(UINT64 token);
VOID ShareAclAdd(UINT64 token, HANDLE pid);
VOID ShareAclRemove(UINT64 token);
bool ShareAclAllowed(ULONGLONG token, HANDLE pid);
void ShareStoreInit();
ShareEntry *ShareFindLocked(UINT64 token);
void ShareRemove(UINT64 token);
void ShareRemoveAll();
bool ScanoutIsActiveMpo(UINT64 key);
bool ScanoutLookup(UINT64 key, ULONG width, ULONG height, ULONG pitch, ULONGLONG *outPhys,
                   ULONG *outFlags = nullptr, bool markFlip = false);
VOID ScanoutSweep(Adapter *a);
bool ScanoutUnbind(Adapter *a, UINT64 key, HANDLE requiredPid = nullptr);
NTSTATUS ScanoutBind(Adapter *a, const SUNXI_GPU_ESC_SCANOUT_BIND *r);
bool ScanoutBindExported(Adapter *a, const WddmAllocation *alloc);
VOID ScanoutDropAll(Adapter *a);
NTSTATUS ShareWrite(SUNXI_WDDM_SHARE_ESC *esc);
NTSTATUS ShareRead(SUNXI_WDDM_SHARE_ESC *esc);
VOID ShareSetZcBlt(UINT64 token, bool ok);
VOID ShareNoteStoreReadLocked(UINT64 token);
VOID ShareNoteGdiOpen(UINT64 token);
sunxi_u32_t ShareZcReply(UINT64 token, bool present);
bool IsRgbaOrder(D3DDDIFORMAT f);
WddmAllocation *AsValidWddmAlloc(void *ptr);
bool ApertureScanoutPhys(const WddmAllocation *alloc, SIZE_T bytes, ULONGLONG *outPhys);
UCHAR *ResolveVramPtr(const Adapter *a, ULONGLONG segAddr, SIZE_T needBytes);
UCHAR *ResolveAllocPtr(const Adapter *a, const WddmAllocation *alloc, ULONG segId, ULONGLONG physAddr,
                       SIZE_T *outBytes);

/* wddm_fence_vidsch.cxx */
BOOLEAN WddmNotifyInterruptSync(Adapter *a, const DXGKARGCB_NOTIFY_INTERRUPT_DATA &notify,
                                ULONG *outReportedFence = nullptr, BOOLEAN useLatestSubmitted = FALSE,
                                BOOLEAN setSubmittedFence = FALSE);
VOID ZcFlushPreempt(Adapter *a, ULONG node);
bool TrackHold(Adapter *a, ULONG node, ULONG fence, ULONG flags, ULONGLONG gpuSeq, ULONG prevFence);
VOID TrackDrop(ULONG node);
VOID TrackAdvance(Adapter *a);
VOID WddmTrackDurationDpcRoutine(PKDPC, PVOID deferredCtx, PVOID, PVOID);
VOID WddmStartFenceTimer(Adapter *a);
VOID WddmFenceDpcRoutine(PKDPC, PVOID deferredCtx, PVOID, PVOID);
VOID WddmVsyncDpcRoutine(PKDPC, PVOID deferredCtx, PVOID, PVOID);
bool VidSchEnsureWorker();
bool VidSchEnqueue(Adapter *a, HANDLE ownerPid, ULONG node, ULONG fence, ULONG prevFence,
                   const VOID *privData, ULONG privBytes,
                   VOID *hwqFenceCpuVa = nullptr, UINT64 hwqFenceId = 0ULL);
VOID VidSchDropNode(ULONG node);
VOID VidSchStopWorker();

/* wddm_query_caps.cxx */
ULONGLONG GpuCoreClockHz(const Adapter *a);
NTSTATUS APIENTRY WddmQueryAdapterInfo(HANDLE hAdapter, const DXGKARG_QUERYADAPTERINFO *q);
NTSTATUS APIENTRY WddmCreateProcess(HANDLE hAdapter, DXGKARG_CREATEPROCESS *p);
NTSTATUS APIENTRY WddmDestroyProcess(HANDLE hAdapter, HANDLE hKmdProcess);
SIZE_T APIENTRY WddmGetRootPageTableSize(HANDLE hAdapter, DXGKARG_GETROOTPAGETABLESIZE *p);
VOID APIENTRY WddmSetRootPageTable(HANDLE hAdapter, const DXGKARG_SETROOTPAGETABLE *p);
VOID PteReleaseBacking(WddmAllocation *alloc);
NTSTATUS WddmUpdatePageTable(Adapter *a, const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *u);
NTSTATUS APIENTRY WddmUpdateMonitorLinkInfo(HANDLE hAdapter, DXGKARG_UPDATEMONITORLINKINFO *p);
#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM2_5)
NTSTATUS APIENTRY WddmSetTargetAdjustedColorimetry2(HANDLE hAdapter, DXGKARG_SETTARGETADJUSTEDCOLORIMETRY2 *p);
#endif
NTSTATUS APIENTRY WddmValidateUpdateAllocationProperty(HANDLE hAdapter, const DXGKARG_VALIDATEUPDATEALLOCPROPERTY *p);
NTSTATUS APIENTRY WddmCreateDevice(HANDLE hAdapter, DXGKARG_CREATEDEVICE *p);
NTSTATUS APIENTRY WddmDestroyDevice(HANDLE hDevice);

/* wddm_alloc_paging.cxx */
NTSTATUS APIENTRY WddmCreateContext(HANDLE hDevice, DXGKARG_CREATECONTEXT *p);
NTSTATUS APIENTRY WddmDestroyContext(HANDLE hContext);
NTSTATUS APIENTRY WddmGetStandardAllocationDriverData(HANDLE hAdapter, DXGKARG_GETSTANDARDALLOCATIONDRIVERDATA *p);
NTSTATUS APIENTRY WddmCreateAllocation(HANDLE hAdapter, DXGKARG_CREATEALLOCATION *p);
NTSTATUS APIENTRY WddmDestroyAllocation(HANDLE hAdapter, const DXGKARG_DESTROYALLOCATION *p);
NTSTATUS APIENTRY WddmDescribeAllocation(HANDLE hAdapter, DXGKARG_DESCRIBEALLOCATION *p);
NTSTATUS APIENTRY WddmOpenAllocation(HANDLE hDevice, const DXGKARG_OPENALLOCATION *p);
NTSTATUS APIENTRY WddmCloseAllocation(HANDLE hDevice, const DXGKARG_CLOSEALLOCATION *p);
NTSTATUS APIENTRY WddmBuildPagingBuffer(HANDLE hAdapter, DXGKARG_BUILDPAGINGBUFFER *p);

/* wddm_zerocopy.cxx */
SIZE_T BltRects(const UCHAR *s, SIZE_T sBytes, SIZE_T sPitch, LONG sW, LONG sH,
                UCHAR *d, SIZE_T dBytes, SIZE_T dPitch, LONG dW, LONG dH,
                const RECT &srcRect, const RECT &dstRect, const RECT *rects, ULONG rectCnt, bool swap);
VOID ZcReleaseIova(WddmAllocation *alloc);
VOID ZcFlushRows(UCHAR *dVa, SIZE_T dVaBytes, ULONG pitch, const RECT *rects, ULONG rectCnt, ULONG height);
SIZE_T ZeroCopyPresentBlt(Adapter *a, const WddmAllocation *src, const WddmAllocation *dst,
                          const RECT &srcRect, const RECT &dstRect, const RECT *rects, ULONG rectCnt,
                          UCHAR *dVa, SIZE_T dVaBytes, bool *outAperture,
                          ULONGLONG pinnedSrcPhys = 0u, ULONGLONG pinnedSrcBytes = 0u);
ZcAsync *ZcAsyncFind(UINT64 token, bool create);
bool ZcQueuePresent(Adapter *a, WddmAllocation *src, WddmAllocation *dst, const DXGKARG_PRESENT *p, ULONG *outJob);
/* The bit of a surface in the set a GDI batch writes (two surfaces may share one: a needless wait). */
constexpr UINT64 GdiTokenBit(UINT64 token) { return token ? 1ULL << ((token * 0x9E3779B97F4A7C15ULL) >> 58) : 0ULL; }
bool ZcQueueGdi(Adapter *a, GdiBatch *b, UINT64 dstBits, ULONG *outJob);
VOID ZcWaitGdi(UINT64 token, ULONG timeoutMs);
bool ZcSubmit(ULONG job, ULONG node, ULONG fence, ULONG prevFence,
              VOID *hwqFenceCpuVa = nullptr, UINT64 hwqFenceId = 0ULL);
VOID ZcDropNode(ULONG node);
VOID ZcDropJob(ULONG job);
VOID ZcWaitCopies(UINT64 token, ULONG timeoutMs);
/* The pages behind a DXGKRNL surface: the aperture segment's MDL, or under GpuMmu (no aperture
 * mapping is made there) the one built from its leaf page table entries. */
static inline PMDL ZcDstMdl(const WddmAllocation *d, SIZE_T *off)
{
    *off = d->ApertureMdl ? d->ApertureMdlOffsetBytes : 0u;
    return d->ApertureMdl ? d->ApertureMdl : d->PteMdl;
}
VOID ZcDropGpuDst(Adapter *a, WddmAllocation *alloc, bool destroyed);
VOID ZcRetargetGpuDst(Adapter *a, WddmAllocation *alloc, bool unmap);
NTSTATUS ZcGpuDstEscape(Adapter *a, SUNXI_WDDM_SHARE_ESC *esc, bool gdi);
bool ZcGpuDstNews(const ZcAsync *z);
VOID ZcStopWorker();
SIZE_T BltFromShareStore(const WddmAllocation *srcAlloc, bool evenIfAllocNewer,
                         UCHAR *d, SIZE_T dBytes, SIZE_T dPitch, const WddmAllocation *dstAlloc,
                         const RECT &srcRect, const RECT &dstRect, const RECT *rects, ULONG rectCnt);
void ShareMarkAllocNewer(const WddmAllocation *alloc);
SIZE_T PatchPresentBlt(Adapter *a, const DXGKARG_PATCH *p, const PresentBltCmd *cmd, const RECT *rects);

/* wddm_gdi_submit.cxx */
VOID GdiRunBatch(Adapter *a, GdiBatch *b);
VOID GdiFreeBatch(GdiBatch *b);
NTSTATUS APIENTRY WddmRenderKm(HANDLE hContext, DXGKARG_RENDER *p);
NTSTATUS APIENTRY WddmRenderGdi(HANDLE hContext, DXGKARG_RENDERGDI *p);
NTSTATUS APIENTRY WddmPatch(HANDLE hAdapter, const DXGKARG_PATCH *p);
NTSTATUS APIENTRY WddmRender(HANDLE hContext, DXGKARG_RENDER *p);
NTSTATUS APIENTRY WddmPresent(HANDLE hContext, DXGKARG_PRESENT *p);
VOID WddmRunPresentBlt(Adapter *a, PVOID privData, UINT privBytes);
NTSTATUS APIENTRY WddmSubmitCommand(HANDLE hAdapter, const DXGKARG_SUBMITCOMMAND *p);
NTSTATUS APIENTRY WddmSubmitCommandVirtual(HANDLE hAdapter, const DXGKARG_SUBMITCOMMANDVIRTUAL *p);
NTSTATUS APIENTRY WddmPreemptCommand(HANDLE hAdapter, const DXGKARG_PREEMPTCOMMAND *p);
NTSTATUS APIENTRY WddmQueryCurrentFence(HANDLE hAdapter, DXGKARG_QUERYCURRENTFENCE *p);

/* wddm_mpo_display.cxx */
bool WddmFormatToDe352(D3DDDIFORMAT fmt, DE352_PIXEL_FORMAT *outFmt, bool *outHasAlpha, ULONG *outBpp);
NTSTATUS APIENTRY WddmSetVidPnSourceAddress(HANDLE hAdapter, const DXGKARG_SETVIDPNSOURCEADDRESS *p);
NTSTATUS APIENTRY WddmCheckMultiPlaneOverlaySupport3(HANDLE hAdapter, DXGKARG_CHECKMULTIPLANEOVERLAYSUPPORT3 *p);
NTSTATUS APIENTRY WddmSetVidPnSourceAddressWithMultiPlaneOverlay3(HANDLE hAdapter, DXGKARG_SETVIDPNSOURCEADDRESSWITHMULTIPLANEOVERLAY3 *p);
NTSTATUS APIENTRY WddmPostMultiPlaneOverlayPresent(HANDLE hAdapter, const DXGKARG_POSTMULTIPLANEOVERLAYPRESENT *p);
NTSTATUS APIENTRY WddmGetMultiPlaneOverlayCaps(HANDLE hAdapter, DXGKARG_GETMULTIPLANEOVERLAYCAPS *p);
NTSTATUS APIENTRY WddmGetPostCompositionCaps(HANDLE hAdapter, DXGKARG_GETPOSTCOMPOSITIONCAPS *p);
NTSTATUS APIENTRY WddmSetPalette(HANDLE hAdapter, const DXGKARG_SETPALETTE *p);

/* wddm_hags_fence.cxx */
NTSTATUS APIENTRY WddmControlInterrupt(HANDLE hAdapter, const DXGK_INTERRUPT_TYPE type, BOOLEAN enable);
#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM2_7)
NTSTATUS APIENTRY WddmControlInterrupt3(HANDLE hAdapter, const DXGKARG_CONTROLINTERRUPT3 *p);
#endif
#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM2_6)
NTSTATUS APIENTRY WddmCollectDiagnosticInfo(PDEVICE_OBJECT physicalDeviceObject, DXGKARG_COLLECTDIAGNOSTICINFO *p);
#endif
NTSTATUS APIENTRY WddmGetScanLine(HANDLE hAdapter, DXGKARG_GETSCANLINE *p);
NTSTATUS APIENTRY WddmResetFromTimeout(HANDLE hAdapter);
NTSTATUS APIENTRY WddmRestartFromTimeout(HANDLE hAdapter);
NTSTATUS APIENTRY WddmCollectDbgInfo(HANDLE hAdapter, const DXGKARG_COLLECTDBGINFO *p);
#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM3_2)
NTSTATUS APIENTRY WddmCollectDbgInfo2(HANDLE hAdapter, DXGKARG_COLLECTDBGINFO2 *p);
NTSTATUS APIENTRY WddmNotifyContextPriorityChange(HANDLE hAdapter, const DXGKARG_NOTIFYCONTEXTPRIORITYCHANGE *p);
#endif
NTSTATUS APIENTRY WddmQueryDependentEngineGroup(HANDLE hAdapter, DXGKARG_QUERYDEPENDENTENGINEGROUP *p);
NTSTATUS APIENTRY WddmQueryEngineStatus(HANDLE hAdapter, DXGKARG_QUERYENGINESTATUS *p);
NTSTATUS APIENTRY WddmResetEngine(HANDLE hAdapter, DXGKARG_RESETENGINE *p);
NTSTATUS APIENTRY WddmCancelCommand(HANDLE hAdapter, const DXGKARG_CANCELCOMMAND *p);
NTSTATUS APIENTRY WddmCalibrateGpuClock(HANDLE hAdapter, UINT32 nodeOrdinal, UINT32 engineOrdinal, DXGKARG_CALIBRATEGPUCLOCK *p);
VOID APIENTRY WddmSetStablePowerState(HANDLE hAdapter, const DXGKARG_SETSTABLEPOWERSTATE *p);
NTSTATUS APIENTRY WddmSetPowerComponentFState(IN_CONST_HANDLE DriverContext, UINT ComponentIndex, UINT FState);
NTSTATUS APIENTRY WddmPowerRuntimeControlRequest(IN_CONST_HANDLE DriverContext, IN LPCGUID PowerControlCode,
                                                 IN OPTIONAL PVOID InBuffer, IN SIZE_T InBufferSize,
                                                 OUT OPTIONAL PVOID OutBuffer, IN SIZE_T OutBufferSize,
                                                 OUT OPTIONAL PSIZE_T BytesReturned);
NTSTATUS APIENTRY WddmPowerRuntimeSetDeviceHandle(IN_CONST_HANDLE DriverContext, IN HANDLE PoDeviceHandle);
NTSTATUS APIENTRY WddmSetPowerState(IN_CONST_PVOID MiniportDeviceContext, IN ULONG HardwareUid,
                                    IN DEVICE_POWER_STATE DevicePowerState, IN POWER_ACTION ActionType);
NTSTATUS APIENTRY WddmGetNodeMetadata(HANDLE hAdapter, UINT nodeOrdinal, DXGKARG_GETNODEMETADATA *p);
NTSTATUS APIENTRY WddmNotifySurpriseRemoval(PVOID miniportDeviceContext, DXGK_SURPRISE_REMOVAL_TYPE removalType);
#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM2_2)
NTSTATUS APIENTRY WddmCreateHwContext(IN_CONST_HANDLE hDevice, INOUT_PDXGKARG_CREATEHWCONTEXT p);
NTSTATUS APIENTRY WddmDestroyHwContext(IN_CONST_HANDLE hHwContext);
NTSTATUS APIENTRY WddmCreateHwQueue(IN_CONST_HANDLE hHwContext, INOUT_PDXGKARG_CREATEHWQUEUE p);
NTSTATUS APIENTRY WddmDestroyHwQueue(IN_CONST_HANDLE hHwQueue);
NTSTATUS APIENTRY WddmSubmitCommandToHwQueue(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_SUBMITCOMMANDTOHWQUEUE p);
NTSTATUS APIENTRY WddmSwitchToHwContextList(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_SWITCHTOHWCONTEXTLIST p);
NTSTATUS APIENTRY WddmResetHwEngine(IN_CONST_HANDLE hAdapter, INOUT_PDXGKARG_RESETHWENGINE p);
#endif
#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM2_3)
NTSTATUS APIENTRY WddmUpdateHwContextState(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_UPDATEHWCONTEXTSTATE p);
#endif
#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM2_4)
NTSTATUS APIENTRY WddmSetSchedulingLogBuffer(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_SETSCHEDULINGLOGBUFFER p);
NTSTATUS APIENTRY WddmSetupPriorityBands(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_SETUPPRIORITYBANDS p);
NTSTATUS APIENTRY WddmNotifyFocusPresent(IN_CONST_HANDLE hAdapter);
NTSTATUS APIENTRY WddmSetContextSchedulingProperties(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_SETCONTEXTSCHEDULINGPROPERTIES p);
NTSTATUS APIENTRY WddmSuspendContext(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_SUSPENDCONTEXT p);
NTSTATUS APIENTRY WddmResumeContext(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_RESUMECONTEXT p);
NTSTATUS APIENTRY WddmResumeHwEngine(IN_CONST_HANDLE hAdapter, INOUT_PDXGKARG_RESUMEHWENGINE p);
#endif
#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM2_5)
NTSTATUS APIENTRY WddmSignalMonitoredFence(IN_CONST_HANDLE hContext, INOUT_PDXGKARG_SIGNALMONITOREDFENCE p);
NTSTATUS APIENTRY WddmPresentToHwQueue(IN_CONST_HANDLE hHwQueue, INOUT_PDXGKARG_PRESENT pPresent);
#endif
#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM3_1)
NTSTATUS APIENTRY WddmCreateNativeFence(IN_CONST_HANDLE hAdapter, INOUT_PDXGKARG_CREATENATIVEFENCE p);
NTSTATUS APIENTRY WddmDestroyNativeFence(INOUT_PDXGKARG_DESTROYNATIVEFENCE p);
NTSTATUS APIENTRY WddmUpdateMonitoredValues(IN_CONST_PDXGKARG_UPDATEMONITOREDVALUES p);
NTSTATUS APIENTRY WddmUpdateCurrentValuesFromCpu(IN_CONST_PDXGKARG_UPDATECURRENTVALUESFROMCPU p);
#endif
#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM3_2)
NTSTATUS APIENTRY WddmOpenNativeFence(IN_CONST_HANDLE hAdapter, INOUT_PDXGKARG_OPENNATIVEFENCE p);
NTSTATUS APIENTRY WddmCloseNativeFence(IN_CONST_HANDLE hAdapter, INOUT_PDXGKARG_CLOSENATIVEFENCE p);
NTSTATUS APIENTRY WddmSetNativeFenceLogBuffer(IN_CONST_PDXGKARG_SETNATIVEFENCELOGBUFFER p);
NTSTATUS APIENTRY WddmUpdateNativeFenceLogs(IN_CONST_PDXGKARG_UPDATENATIVEFENCELOGS p);
NTSTATUS APIENTRY WddmQueryInterface(IN_CONST_PVOID MiniportDeviceContext, IN_PQUERY_INTERFACE QueryInterface);
#endif

} // namespace sunxi_wddm
