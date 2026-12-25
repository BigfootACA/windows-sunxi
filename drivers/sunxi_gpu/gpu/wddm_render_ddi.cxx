/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "wddm_render_internal.hxx"

/* Global (declared extern in wddm_render_ddi.hxx): not in the internal namespace. */
ULONG g_SunxiApertureCached = 1u;
ULONG g_SunxiZeroCopy = 1u;
ULONG g_SunxiGpuDstWrite = 1u;   /* Parameters\GpuDstWrite: offer staging surfaces for GPU-written presents */
ULONG g_SunxiScanoutIommu = 1u;  /* Parameters\ScanoutIommu: primaries behind the IOMMU are scanned out through it (DE0 translating) */
ULONG g_SunxiGdiAccel = 1u;     /* Parameters\GdiAccel: GDI hardware acceleration (DxgkDdiRenderKm / RenderGdi, GDI surfaces); 0 = off */
volatile LONG g_GdiAccelActive = 0;   /* reported in DRIVERCAPS (GdiAccel and a cache-coherent aperture) */
ULONG g_SunxiWddmInterface24 = 0u;    /* Parameters\WddmInterface24 (default 0): DDI interface 2.4 at WDDM 2.0 (docs/gpu-perf-counters.md) */
ULONG g_SunxiWddmGpuMmu = 0u;         /* Parameters\WddmGpuMmu (default 0): 1=WDDM 2.0+GpuMmu, 2=WDDM 2.1+GpuMmu */
ULONG g_SunxiWddmMpo = 1u;            /* Parameters\WddmMpo (when WddmGpuMmu >= 2): 0 off, 1 video, OpenGL and Vulkan windows, 2 every window */
ULONG g_SunxiWddmTargetVersion = 0x3200u; /* Parameters\WddmTargetVersion (default 0x3200 = WDDM 3.2) */
ULONG g_SunxiHags = 1u;                   /* Parameters\SunxiHags (default 1): WDDM 2.7+/3.2 HAGS Hardware Queues (#82) */
ULONG g_SunxiNativeFence = 1u;            /* Parameters\SunxiNativeFence (default 1): WDDM 3.1+/3.2 Native GPU Fence (#82) */

namespace sunxi_wddm {

WCHAR g_WddmServiceRegPath[256] = {};
PDXGKDDI_QUERYADAPTERINFO g_DodQueryAdapterInfo = nullptr;
PDXGKDDI_SET_POWER_STATE  g_DodSetPowerState    = nullptr;
/*
 * WDDM 2.0 in physical mode (docs/plan.md §8.1 step 1): DDI interface
 * WDDM2_0, DRIVERCAPS WDDMv2, QUERYSEGMENT4 + PHYSICALADAPTERCAPS,
 * CalibrateGpuClock/SetStablePowerState, AcquireHandleData. No GPU VA:
 * allocation and patch lists as at 1.3. Chosen in DriverEntry.
 */
bool g_WddmV2 = false;
/*
 * Parameters\ApertureCached (default 1: with it a 1920x1080 blt-model
 * window went from 37 to 61 frames a second, the present blt from 16 to
 * 7 ms; 0 = as before). The aperture pages are a CPU-side
 * store only: the GPU and the DE never read them (the GPU works on the KMD's
 * own BOs, the DE on the carve-out), yet VidMm maps them write-combined
 * unless the segment is CacheCoherent and the allocation Cached, and reading
 * write-combined memory runs at about 150 MB/s on this SoC. 1 = declare the
 * segment CacheCoherent and every allocation but a primary Cached, so the
 * present blt into a window's surface and DWM taking that surface work on
 * cached memory. 2 = primaries as well (the flip copy below is then a cached
 * read): a primary whose pages happen to be contiguous is then copied like
 * any other instead of scanned out in place, because the DE would not see
 * what is still in the CPU cache. With 2 (then written as 1) the console
 * once stayed on the boot logo with no flip at all, cause unknown; that was
 * before primaries were scanned out of their BOs.
 * (g_SunxiApertureCached itself is global: defined above this namespace.)
 */
volatile LONG g_StatFlipCopySlots = 1;   /* 2 while the flip copies alternate between two buffers */

/* Per-adapter DMA fence state (Adapter::NodeLast*, task 11); readers without an adapter get zeros. */
static_assert(RTL_NUMBER_OF_FIELD(Adapter, NodeLastSubmitted) == kWddmEngineNodeCount, "fence node count");
volatile LONG g_NoAdapterFences[kWddmEngineNodeCount] = {};
volatile LONG g_WddmNodeSubmitCount[kWddmEngineNodeCount] = {};
volatile LONG g_WddmNodePreemptCount[kWddmEngineNodeCount] = {};
volatile LONG g_WddmTraceWriteIdx = 0;
WddmTraceEntry g_WddmTraceRing[kWddmTraceRingSize] = {};
volatile LONG g_LogSetAddrCount = 0;
/*
 * PrimaryAddress exactly as DXGKRNL passed it to SetVidPnSourceAddress, per
 * source. CRTC_VSYNC must report this value: DXGKRNL retires a queued flip
 * only when the vsync's PhysicalAddress matches the address it programmed.
 * Reporting the CPU physical address (VramPhys + offset for the local VRAM
 * segment) never matched, every dwm flip stayed pending and VidSch declared a
 * hardware hang (TDR 0x117 with no DMA packet outstanding, 1.0.0.28).
 */
volatile LONG64 g_WddmFlipAddr[DOD_MAX_SOURCES] = {};
volatile LONG g_WddmFlipAddrValid[DOD_MAX_SOURCES] = {};
ULONG g_DriverCapsDiag = 0u;
bool g_Wddm22Active = false;
DXGK_WDDMVERSION g_ActiveWddmVersion = DXGKDDI_WDDMv2;
ULONG g_ActiveDdiVersion = DXGKDDI_INTERFACE_VERSION_WDDM2_0;
volatile LONG g_VsyncSourceMask = 0;
volatile LONG g_VsyncTypeMask[4] = {}; /* 0=CRTC_VSYNC, 1=MPO1, 2=MPO2, 3=MPO3 */
volatile LONG g_MpoFlipPending[DOD_MAX_SOURCES] = {};
volatile LONG g_NonMpoFlipPending[DOD_MAX_SOURCES] = {};
volatile LONG g_StatCtrlInt3Calls = 0;
volatile LONG g_StatDiagInfoCalls = 0;
volatile LONG g_StatDbgInfo2Calls = 0;
volatile LONG g_StatCtxPrioCalls = 0;
volatile LONG g_StatFeatureQueries = 0;
volatile LONG g_StatFeatureHwSchQueries = 0;
volatile LONG g_StatFeatureNfQueries = 0;
volatile LONG g_StatHwCtxCreated = 0;
volatile LONG g_StatHwCtxActive = 0;
volatile LONG g_StatHwQueueCreated = 0;
volatile LONG g_StatHwQueueActive = 0;
volatile LONG g_StatSuspendCtxCalls = 0;
volatile LONG g_StatPriorityBandCalls = 0;
volatile LONG g_StatSchedPropCalls = 0;
volatile LONG g_StatResetHwEngineCalls = 0;
volatile LONG g_StatNfCreated = 0;
volatile LONG g_StatNfActive = 0;
volatile LONG g_StatNfOpened = 0;
volatile LONG64 g_StatHwqSubmits = 0;
volatile LONG64 g_StatHwqPresents = 0;
volatile LONG64 g_StatHwqSignals = 0;
volatile LONG64 g_StatNfMonitoredUpdates = 0;
volatile LONG64 g_StatNfCpuCurrentUpdates = 0;
volatile LONG64 g_StatNfInterruptsSignaled = 0;
bool g_OsHwSchEnabled = false;
bool g_OsNativeFenceEnabled = false;

volatile LONG g_StatMpoCapsCalls = 0;
ULONG g_LastMpoRejectCode = 0u;
ULONG g_LastMpoRejectAux = 0u;
MpoLayerState g_MpoLayers[DOD_MAX_SOURCES][kMpoMaxPlanes] = {};

MpoTraceEntry g_MpoTrace[kMpoTraceCount] = {};
volatile LONG g_MpoTraceSeq = 0;

volatile LONG g_MpoActive[DOD_MAX_SOURCES] = {};
volatile LONG g_VsyncMpo2Enabled = 0;
volatile LONG g_StatMpoChecks = 0;
volatile LONG g_StatMpoCheckYes = 0;
volatile LONG g_StatMpoCheckNo = 0;
volatile LONG g_StatMpoFlips = 0;
volatile LONG g_StatMpoMultiFlips = 0;
volatile LONG g_LogMpoCheck = 0;
volatile LONG g_LogMpoFlip = 0;
volatile LONG64 g_LogVsyncAddr = -1;
volatile LONG g_LogSetAddrDbg = 0;
volatile LONG g_LogVsyncDbg = 0;
volatile LONG g_LogApertureWarn = 0;
volatile LONG g_WddmFlipCopies = 0; /* primaries copied into the carve-out for scan-out (WDDM 2.x) */
/*
 * Console frame rate: what the display side of a frame costs. Counted
 * since the previous "console frames" line, which follows every 64th flip.
 */
volatile LONG g_StatFlips = 0;          /* SetVidPnSourceAddress with a primary */
volatile LONG64 g_StatFlipCopyTicks = 0;/* in the copies into the carve-out */
volatile LONG g_StatFlipCopies = 0;
volatile LONG g_StatVsyncs = 0;         /* CRTC_VSYNC notifications */
volatile LONG g_StatPresentFlip = 0;    /* DxgkDdiPresent calls, by kind */
volatile LONG g_StatPresentBlt = 0;
volatile LONG g_StatPresentOther = 0;
volatile LONG64 g_StatLastAt = 0;       /* KeQueryInterruptTime at the previous line */
volatile LONG g_LogOpenAllocDbg = 0;
bool g_VramFromFirmware = false;   /* VramVa maps the firmware GOP reserve (unmap, do not free) */
volatile LONG g_LogPresentCount = 0;
volatile LONG g_LogPagingCount = 0;
volatile LONG g_LogCtrlIntCount = 0;
volatile LONG g_LogSubmitCount = 0;
volatile LONG g_LogPreemptCount = 0;

} // namespace sunxi_wddm

using namespace sunxi_wddm;

VOID SunxiGpuWddmStartAdapter(Adapter *a)
{
    if (!a) return;
    InterlockedExchangePointer(reinterpret_cast<PVOID volatile *>(&g_ScanoutAdapter), a);
    RtlZeroMemory(g_MpoLayers, sizeof(g_MpoLayers));
    for (ULONG s = 0u; s < DOD_MAX_SOURCES; ++s) {
        InterlockedExchange(&g_MpoActive[s], 0);
        InterlockedExchange(&g_MpoFlipPending[s], 0);
        InterlockedExchange(&g_NonMpoFlipPending[s], 0);
    }
    for (ULONG t = 0u; t < 4u; ++t) InterlockedExchange(&g_VsyncTypeMask[t], 0);
    InterlockedExchange(&g_VsyncMpo2Enabled, 0);
    InterlockedExchange(&g_VsyncSourceMask, 0);
    InterlockedExchange(&g_WddmInReset, 0);

    for (ULONG i = 0u; i < kWddmEngineNodeCount; ++i) {
        InterlockedExchange(&a->NodeLastSubmitted[i], 0);
        InterlockedExchange(&a->NodeLastCompleted[i], 0);
        InterlockedExchange(&a->PreemptPending[i], 0);
        InterlockedExchange(&a->PreemptInProgress[i], 0);
        InterlockedExchange(&g_WddmNodeSubmitCount[i], 0);
        InterlockedExchange(&g_WddmNodePreemptCount[i], 0);
    }
    InterlockedExchange(&g_WddmTraceWriteIdx, 0);
    RtlZeroMemory(g_WddmTraceRing, sizeof(g_WddmTraceRing));
    InterlockedExchange(&g_LogSubmitCount, 0);
    InterlockedExchange(&g_LogPreemptCount, 0);

#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM3_2)
    g_OsHwSchEnabled = false;
    g_OsNativeFenceEnabled = false;
    if (a->Dxg.DeviceHandle && a->Dxg.DxgkCbQueryServices && g_ActiveWddmVersion >= DXGKDDI_WDDMv3_1) {
        DXGK_FEATURE_INTERFACE featIf = {};
        featIf.Size = sizeof(featIf);
        featIf.Version = DXGK_FEATURE_INTERFACE_VERSION_1;
        NTSTATUS fst = a->Dxg.DxgkCbQueryServices(
            a->Dxg.DeviceHandle, DxgkServicesFeature, reinterpret_cast<PINTERFACE>(&featIf));
        if (NT_SUCCESS(fst) && featIf.IsFeatureEnabled) {
            DXGKARGCB_ISFEATUREENABLED2 qHw = {};
            qHw.FeatureId = DXGK_FEATURE_HWSCH;
            if (NT_SUCCESS(featIf.IsFeatureEnabled(a->Dxg.DeviceHandle, &qHw))) {
                g_OsHwSchEnabled = (qHw.Result.Enabled != 0u);
            }
            DXGKARGCB_ISFEATUREENABLED2 qNf = {};
            qNf.FeatureId = DXGK_FEATURE_NATIVE_FENCE;
            if (NT_SUCCESS(featIf.IsFeatureEnabled(a->Dxg.DeviceHandle, &qNf))) {
                g_OsNativeFenceEnabled = (qNf.Result.Enabled != 0u);
            }
            SunxiGpuLog(
                "SUNXI_KMD: OS Feature Handshake HWSCH=(en=%u avail=%u ver=%u) NF=(en=%u avail=%u ver=%u)\n",
                static_cast<ULONG>(qHw.Result.Enabled), static_cast<ULONG>(qHw.Result.Available),
                static_cast<ULONG>(qHw.Result.Version),
                static_cast<ULONG>(qNf.Result.Enabled), static_cast<ULONG>(qNf.Result.Available),
                static_cast<ULONG>(qNf.Result.Version));
            if (featIf.InterfaceDereference) featIf.InterfaceDereference(featIf.Context);
        } else {
            SunxiGpuLog("SUNXI_KMD: DxgkServicesFeature query status=0x%08lx\n", static_cast<ULONG>(fst));
        }
    }
#endif

    static const SIZE_T kTrySizes[] = {
        64ULL * 1024ULL * 1024ULL,
        32ULL * 1024ULL * 1024ULL,
        16ULL * 1024ULL * 1024ULL,
    };
    PHYSICAL_ADDRESS low = {};
    PHYSICAL_ADDRESS high = {};
    high.QuadPart = 0xFFFFFFFFFLL; /* 36-bit A733 physical bus */
    PHYSICAL_ADDRESS boundary = {};

    a->VramVa = nullptr;
    a->VramPhys.QuadPart = 0LL;
    a->VramBytes = 0u;
    g_VramFromFirmware = false;

    /*
     * Preferred: the firmware's reserved GOP framebuffer region (_DSD
     * sunxi,gop-framebuffer {Base, ReservedBytes, ...}). edk2-sunxi reserves
     * it as EfiReservedMemoryType below 4 GiB, so it is contiguous and present
     * however long Windows has run; a restart-device into render mode could
     * not get even 16 MiB from MmAllocateContiguousMemory (1.0.0.30 kd:
     * "local VRAM NOT allocated"), and the primaries then had no bus address.
     * The first frame is the live GOP image: not zeroed.
     */
    if (a->Firmware.Base && a->Firmware.Bytes >= kTrySizes[ARRAYSIZE(kTrySizes) - 1]) {
        PHYSICAL_ADDRESS pa = {};
        pa.QuadPart = static_cast<LONGLONG>(a->Firmware.Base);
        PVOID va = MmMapIoSpaceEx(pa, static_cast<SIZE_T>(a->Firmware.Bytes), PAGE_READWRITE | PAGE_WRITECOMBINE);
        if (va) {
            a->VramVa = va;
            a->VramPhys = pa;
            a->VramBytes = static_cast<SIZE_T>(a->Firmware.Bytes);
            g_VramFromFirmware = true;
        }
    }

    for (SIZE_T sz : kTrySizes) {
        if (a->VramVa) break;
        PVOID va = MmAllocateContiguousMemorySpecifyCache(sz, low, high, boundary, MmWriteCombined);
        if (va) {
            RtlZeroMemory(va, sz);
            a->VramVa = va;
            a->VramPhys = MmGetPhysicalAddress(va);
            a->VramBytes = sz;
            break;
        }
    }
    /*
     * Without this segment the primaries land in the (non-contiguous)
     * aperture and cannot be scanned out: say so, it is otherwise silent.
     */
    SunxiGpuLog(
        "SUNXI_KMD: local VRAM %s: %lu MiB at 0x%llx (firmware reserve 0x%llx bytes)\n",
        !a->VramVa ? "NOT allocated (no firmware reserve >= 16 MiB, no contiguous 16..64 MiB)" :
        g_VramFromFirmware ? "from firmware GOP reserve" : "allocated (contiguous)",
        static_cast<ULONG>(a->VramBytes >> 20), static_cast<ULONGLONG>(a->VramPhys.QuadPart),
        static_cast<ULONGLONG>(a->Firmware.Bytes));

    KeInitializeTimer(&a->VsyncTimer);
    KeInitializeDpc(&a->VsyncDpc, WddmVsyncDpcRoutine, a);
    InterlockedExchange(&a->VsyncEnabled, 0);
    for (ULONG t = 0u; t < 4u; ++t) InterlockedExchange(&g_VsyncTypeMask[t], 0);
    for (ULONG s = 0u; s < DOD_MAX_SOURCES; ++s) {
        InterlockedExchange(&g_MpoFlipPending[s], 0);
        InterlockedExchange(&g_NonMpoFlipPending[s], 0);
    }
    InterlockedExchange(&g_VsyncSourceMask, 0);
    InterlockedExchange(&a->VsyncTimerInit, 1);

    KeInitializeTimer(&a->FenceTimer);
    KeInitializeDpc(&a->FenceDpc, WddmFenceDpcRoutine, a);
    InterlockedExchange(&a->FenceTimerRunning, 0);
    InterlockedExchange(&a->FenceSubmitGen, 0);
    InterlockedExchange(&a->FenceIdleTicks, 0);
    InterlockedExchange(&a->FenceTimerInit, 1);

    KeInitializeTimer(&a->TrackDurationTimer);
    KeInitializeDpc(&a->TrackDurationDpc, WddmTrackDurationDpcRoutine, a);
    InterlockedExchange(&a->TrackDurationTimerInit, 1);

    SunxiGpuPmBindAndStart(
        &a->Gpu,
        a->Dxg.DeviceHandle,
        reinterpret_cast<VOID (NTAPI *)(HANDLE, ULONG)>(a->Dxg.DxgkCbSetPowerComponentActive),
        reinterpret_cast<VOID (NTAPI *)(HANDLE, ULONG)>(a->Dxg.DxgkCbSetPowerComponentIdle),
        reinterpret_cast<VOID (NTAPI *)(HANDLE, ULONG)>(a->Dxg.DxgkCbCompleteFStateTransition),
        reinterpret_cast<NTSTATUS (NTAPI *)(HANDLE, BOOLEAN (NTAPI *)(PVOID), PVOID, ULONG, PBOOLEAN)>(
            a->Dxg.DxgkCbSynchronizeExecution));

    TraceLoggingWrite(SunxiTrace, "WddmRender",
        TraceLoggingString("StartAdapter", "Step"),
        TraceLoggingHexUInt64(static_cast<ULONGLONG>(a->VramPhys.QuadPart), "VramPhys"),
        TraceLoggingHexUInt64(static_cast<ULONGLONG>(a->VramBytes), "VramBytes"));
}

VOID SunxiGpuWddmStopAdapter(Adapter *a)
{
    if (!a) return;

    VidSchStopWorker();
    SunxiGpuPmStop(&a->Gpu);

    InterlockedExchange(&a->VsyncEnabled, 0);
    for (ULONG t = 0u; t < 4u; ++t) InterlockedExchange(&g_VsyncTypeMask[t], 0);
    for (ULONG s = 0u; s < DOD_MAX_SOURCES; ++s) {
        InterlockedExchange(&g_MpoFlipPending[s], 0);
        InterlockedExchange(&g_NonMpoFlipPending[s], 0);
    }
    InterlockedExchange(&g_VsyncSourceMask, 0);
    if (InterlockedExchange(&a->VsyncTimerInit, 0) != 0) {
        KeCancelTimer(&a->VsyncTimer);
    }
    if (InterlockedExchange(&a->FenceTimerInit, 0) != 0) {
        InterlockedExchange(&a->FenceTimerRunning, 0);
        KeCancelTimer(&a->FenceTimer);
    }
    if (InterlockedExchange(&a->TrackDurationTimerInit, 0) != 0) {
        KeCancelTimer(&a->TrackDurationTimer);
    }
    KeFlushQueuedDpcs();
    TrackDrop(~0u);
    ShareRemoveAll();
    ScanoutDropAll(a);
    InterlockedExchangePointer(reinterpret_cast<PVOID volatile *>(&g_ScanoutAdapter), nullptr);

    if (a->VramVa) {
        if (g_VramFromFirmware) {
            MmUnmapIoSpace(a->VramVa, a->VramBytes);   /* firmware reserve: only mapped */
            g_VramFromFirmware = false;
        } else {
            MmFreeContiguousMemory(a->VramVa);
        }
        a->VramVa = nullptr;
        a->VramPhys.QuadPart = 0LL;
        a->VramBytes = 0u;
    }
}

NTSTATUS SunxiGpuInitializeWddmRenderDriver(
    PDRIVER_OBJECT driverObject,
    PUNICODE_STRING registryPath,
    const KMDDOD_INITIALIZATION_DATA *dodBase,
    const WCHAR *serviceRegPath,
    bool wddm2)
{
    if (!driverObject || !registryPath || !dodBase) return STATUS_INVALID_PARAMETER;
    g_WddmV2 = wddm2;

    ShareStoreInit();

    if (serviceRegPath && serviceRegPath[0] != L'\0') {
        ULONG i = 0u;
        while (serviceRegPath[i] != L'\0' && i + 1u < ARRAYSIZE(g_WddmServiceRegPath)) {
            g_WddmServiceRegPath[i] = serviceRegPath[i];
            ++i;
        }
        g_WddmServiceRegPath[i] = L'\0';
    }
    g_DodQueryAdapterInfo = dodBase->DxgkDdiQueryAdapterInfo;
    g_DodSetPowerState    = dodBase->DxgkDdiSetPowerState;

    auto populateInit = [&](DRIVER_INITIALIZATION_DATA *outInit, ULONG ddiVer, DXGK_WDDMVERSION wddmVer) {
        RtlZeroMemory(outInit, sizeof(*outInit));
        outInit->Version = ddiVer;
        g_ActiveDdiVersion = ddiVer;
        g_ActiveWddmVersion = wddmVer;
        g_Wddm22Active = (ddiVer >= DXGKDDI_INTERFACE_VERSION_WDDM2_2);

        if (wddm2) {
            outInit->DxgkDdiCalibrateGpuClock = WddmCalibrateGpuClock;
            outInit->DxgkDdiSetStablePowerState = WddmSetStablePowerState;
            outInit->DxgkDdiPowerRuntimeSetDeviceHandle = WddmPowerRuntimeSetDeviceHandle;
            if (g_SunxiWddmGpuMmu != 0u) {
                outInit->DxgkDdiCreateProcess = WddmCreateProcess;
                outInit->DxgkDdiDestroyProcess = WddmDestroyProcess;
                outInit->DxgkDdiGetRootPageTableSize = WddmGetRootPageTableSize;
                outInit->DxgkDdiSetRootPageTable = WddmSetRootPageTable;
                outInit->DxgkDdiSubmitCommandVirtual = WddmSubmitCommandVirtual;
                outInit->DxgkDdiRenderGdi = WddmRenderGdi;
            }
            if (ddiVer >= DXGKDDI_INTERFACE_VERSION_WDDM2_1) {
                outInit->DxgkDdiUpdateMonitorLinkInfo = WddmUpdateMonitorLinkInfo;
                outInit->DxgkDdiValidateUpdateAllocationProperty = WddmValidateUpdateAllocationProperty;
                if (g_SunxiWddmMpo != 0u) {
                    outInit->DxgkDdiCheckMultiPlaneOverlaySupport3 = WddmCheckMultiPlaneOverlaySupport3;
                    outInit->DxgkDdiSetVidPnSourceAddressWithMultiPlaneOverlay3 = WddmSetVidPnSourceAddressWithMultiPlaneOverlay3;
                    outInit->DxgkDdiPostMultiPlaneOverlayPresent = WddmPostMultiPlaneOverlayPresent;
                    if (ddiVer >= DXGKDDI_INTERFACE_VERSION_WDDM2_2) {
                        outInit->DxgkDdiGetMultiPlaneOverlayCaps = WddmGetMultiPlaneOverlayCaps;
                        outInit->DxgkDdiGetPostCompositionCaps = WddmGetPostCompositionCaps;
                    }
                }
            }
#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM2_5)
            if (ddiVer >= DXGKDDI_INTERFACE_VERSION_WDDM2_5) {
                outInit->DxgkDdiSetTargetAdjustedColorimetry2 = WddmSetTargetAdjustedColorimetry2;
            }
#endif
#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM2_6)
            if (ddiVer >= DXGKDDI_INTERFACE_VERSION_WDDM2_6) {
                outInit->DxgkDdiCollectDiagnosticInfo = WddmCollectDiagnosticInfo;
            }
#endif
#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM2_7)
            if (ddiVer >= DXGKDDI_INTERFACE_VERSION_WDDM2_7) {
                outInit->DxgkDdiControlInterrupt3 = WddmControlInterrupt3;
                if (g_SunxiWddmGpuMmu != 0u && g_SunxiHags != 0u) {
                    outInit->DxgkDdiCreateHwContext = WddmCreateHwContext;
                    outInit->DxgkDdiDestroyHwContext = WddmDestroyHwContext;
                    outInit->DxgkDdiCreateHwQueue = WddmCreateHwQueue;
                    outInit->DxgkDdiDestroyHwQueue = WddmDestroyHwQueue;
                    outInit->DxgkDdiSubmitCommandToHwQueue = WddmSubmitCommandToHwQueue;
                    outInit->DxgkDdiSwitchToHwContextList = WddmSwitchToHwContextList;
                    outInit->DxgkDdiResetHwEngine = WddmResetHwEngine;
                    outInit->DxgkDdiUpdateHwContextState = WddmUpdateHwContextState;
                    outInit->DxgkDdiSetSchedulingLogBuffer = WddmSetSchedulingLogBuffer;
                    outInit->DxgkDdiSetupPriorityBands = WddmSetupPriorityBands;
                    outInit->DxgkDdiNotifyFocusPresent = WddmNotifyFocusPresent;
                    outInit->DxgkDdiSetContextSchedulingProperties = WddmSetContextSchedulingProperties;
                    outInit->DxgkDdiSuspendContext = WddmSuspendContext;
                    outInit->DxgkDdiResumeContext = WddmResumeContext;
                    outInit->DxgkDdiResumeHwEngine = WddmResumeHwEngine;
                    outInit->DxgkDdiSignalMonitoredFence = WddmSignalMonitoredFence;
                    outInit->DxgkDdiPresentToHwQueue = WddmPresentToHwQueue;
                }
            }
#endif
#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM3_1)
            if (ddiVer >= DXGKDDI_INTERFACE_VERSION_WDDM3_1 && g_SunxiWddmGpuMmu != 0u && g_SunxiNativeFence != 0u) {
                outInit->DxgkDdiCreateNativeFence = WddmCreateNativeFence;
                outInit->DxgkDdiDestroyNativeFence = WddmDestroyNativeFence;
                outInit->DxgkDdiUpdateMonitoredValues = WddmUpdateMonitoredValues;
                outInit->DxgkDdiUpdateCurrentValuesFromCpu = WddmUpdateCurrentValuesFromCpu;
            }
#endif
#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM3_2)
            if (ddiVer >= DXGKDDI_INTERFACE_VERSION_WDDM3_2) {
                outInit->DxgkDdiCollectDbgInfo2 = WddmCollectDbgInfo2;
                outInit->DxgkDdiNotifyContextPriorityChange = WddmNotifyContextPriorityChange;
                outInit->DxgkDdiQueryInterface = WddmQueryInterface;
                if (g_SunxiWddmGpuMmu != 0u && g_SunxiNativeFence != 0u) {
                    outInit->DxgkDdiOpenNativeFence = WddmOpenNativeFence;
                    outInit->DxgkDdiCloseNativeFence = WddmCloseNativeFence;
                    outInit->DxgkDdiSetNativeFenceLogBuffer = WddmSetNativeFenceLogBuffer;
                    outInit->DxgkDdiUpdateNativeFenceLogs = WddmUpdateNativeFenceLogs;
                }
            }
#endif
        }

        /* Shared Display / VidPN / Power / Cursor / Escape / Interrupt DDIs */
        outInit->DxgkDdiAddDevice = dodBase->DxgkDdiAddDevice;
        outInit->DxgkDdiStartDevice = dodBase->DxgkDdiStartDevice;
        outInit->DxgkDdiStopDevice = dodBase->DxgkDdiStopDevice;
        outInit->DxgkDdiRemoveDevice = dodBase->DxgkDdiRemoveDevice;
        outInit->DxgkDdiResetDevice = dodBase->DxgkDdiResetDevice;
        outInit->DxgkDdiUnload = dodBase->DxgkDdiUnload;
        outInit->DxgkDdiStopDeviceAndReleasePostDisplayOwnership = dodBase->DxgkDdiStopDeviceAndReleasePostDisplayOwnership;
        outInit->DxgkDdiSetPowerState = WddmSetPowerState;
        outInit->DxgkDdiSetPowerComponentFState = WddmSetPowerComponentFState;
        outInit->DxgkDdiPowerRuntimeControlRequest = WddmPowerRuntimeControlRequest;
        outInit->DxgkDdiQueryChildRelations = dodBase->DxgkDdiQueryChildRelations;
        if (!outInit->DxgkDdiQueryInterface) {
            outInit->DxgkDdiQueryInterface = dodBase->DxgkDdiQueryInterface;
        }
        outInit->DxgkDdiQueryChildStatus = dodBase->DxgkDdiQueryChildStatus;
        outInit->DxgkDdiQueryDeviceDescriptor = dodBase->DxgkDdiQueryDeviceDescriptor;
        outInit->DxgkDdiDispatchIoRequest = dodBase->DxgkDdiDispatchIoRequest;
        outInit->DxgkDdiInterruptRoutine = dodBase->DxgkDdiInterruptRoutine;
        outInit->DxgkDdiDpcRoutine = dodBase->DxgkDdiDpcRoutine;
        outInit->DxgkDdiSetPointerPosition = dodBase->DxgkDdiSetPointerPosition;
        outInit->DxgkDdiSetPointerShape = dodBase->DxgkDdiSetPointerShape;
        outInit->DxgkDdiEscape = dodBase->DxgkDdiEscape;
        outInit->DxgkDdiSetVidPnSourceVisibility = dodBase->DxgkDdiSetVidPnSourceVisibility;
        outInit->DxgkDdiIsSupportedVidPn = dodBase->DxgkDdiIsSupportedVidPn;
        outInit->DxgkDdiEnumVidPnCofuncModality = dodBase->DxgkDdiEnumVidPnCofuncModality;
        outInit->DxgkDdiCommitVidPn = dodBase->DxgkDdiCommitVidPn;
        outInit->DxgkDdiRecommendFunctionalVidPn = dodBase->DxgkDdiRecommendFunctionalVidPn;
        outInit->DxgkDdiRecommendMonitorModes = dodBase->DxgkDdiRecommendMonitorModes;
        outInit->DxgkDdiUpdateActiveVidPnPresentPath = dodBase->DxgkDdiUpdateActiveVidPnPresentPath;
        outInit->DxgkDdiQueryVidPnHWCapability = dodBase->DxgkDdiQueryVidPnHWCapability;
        outInit->DxgkDdiSystemDisplayEnable = dodBase->DxgkDdiSystemDisplayEnable;
        outInit->DxgkDdiSystemDisplayWrite = dodBase->DxgkDdiSystemDisplayWrite;

        /* Full WDDM 3D Render / Memory / Scheduling DDIs */
        outInit->DxgkDdiQueryAdapterInfo = WddmQueryAdapterInfo;
        outInit->DxgkDdiCreateDevice = WddmCreateDevice;
        outInit->DxgkDdiDestroyDevice = WddmDestroyDevice;
        outInit->DxgkDdiCreateContext = WddmCreateContext;
        outInit->DxgkDdiDestroyContext = WddmDestroyContext;
        outInit->DxgkDdiGetStandardAllocationDriverData = WddmGetStandardAllocationDriverData;
        outInit->DxgkDdiCreateAllocation = WddmCreateAllocation;
        outInit->DxgkDdiDestroyAllocation = WddmDestroyAllocation;
        outInit->DxgkDdiDescribeAllocation = WddmDescribeAllocation;
        outInit->DxgkDdiOpenAllocation = WddmOpenAllocation;
        outInit->DxgkDdiCloseAllocation = WddmCloseAllocation;
        outInit->DxgkDdiBuildPagingBuffer = WddmBuildPagingBuffer;
        outInit->DxgkDdiPatch = WddmPatch;
        outInit->DxgkDdiRender = WddmRender;
        outInit->DxgkDdiRenderKm = WddmRenderKm;
        outInit->DxgkDdiPresent = WddmPresent;
        outInit->DxgkDdiSubmitCommand = WddmSubmitCommand;
        outInit->DxgkDdiPreemptCommand = WddmPreemptCommand;
        outInit->DxgkDdiQueryCurrentFence = WddmQueryCurrentFence;
        outInit->DxgkDdiSetVidPnSourceAddress = WddmSetVidPnSourceAddress;
        outInit->DxgkDdiSetPalette = WddmSetPalette;
        outInit->DxgkDdiControlInterrupt = WddmControlInterrupt;
        outInit->DxgkDdiGetScanLine = WddmGetScanLine;
        outInit->DxgkDdiResetFromTimeout = WddmResetFromTimeout;
        outInit->DxgkDdiRestartFromTimeout = WddmRestartFromTimeout;
        outInit->DxgkDdiCollectDbgInfo = WddmCollectDbgInfo;
        outInit->DxgkDdiQueryDependentEngineGroup = WddmQueryDependentEngineGroup;
        outInit->DxgkDdiQueryEngineStatus = WddmQueryEngineStatus;
        outInit->DxgkDdiResetEngine = WddmResetEngine;
        outInit->DxgkDdiCancelCommand = WddmCancelCommand;
        outInit->DxgkDdiGetNodeMetadata = WddmGetNodeMetadata;
        outInit->DxgkDdiNotifySurpriseRemoval = WddmNotifySurpriseRemoval;
    };

    DRIVER_INITIALIZATION_DATA init = {};
    NTSTATUS s = STATUS_UNSUCCESSFUL;
    if (!wddm2) {
        populateInit(&init, DXGKDDI_INTERFACE_VERSION_WDDM1_3, DXGKDDI_WDDMv1_3);
        s = DxgkInitialize(driverObject, registryPath, &init);
    } else if (g_SunxiWddmInterface24) {
        populateInit(&init, DXGKDDI_INTERFACE_VERSION_WDDM2_4, DXGKDDI_WDDMv2);
        s = DxgkInitialize(driverObject, registryPath, &init);
    } else if (g_SunxiWddmGpuMmu >= 2u && g_SunxiWddmMpo != 0u) {
        struct WddmLadderEntry {
            ULONG targetKey;
            ULONG ddiVer;
            DXGK_WDDMVERSION wddmVer;
            const char *name;
        };
        static const WddmLadderEntry kLadder[] = {
#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM3_2)
            { 0x3200u, DXGKDDI_INTERFACE_VERSION_WDDM3_2, DXGKDDI_WDDMv3_2, "WDDM 3.2" },
#endif
#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM3_1)
            { 0x3100u, DXGKDDI_INTERFACE_VERSION_WDDM3_1, DXGKDDI_WDDMv3_1, "WDDM 3.1" },
#endif
#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM3_0)
            { 0x3000u, DXGKDDI_INTERFACE_VERSION_WDDM3_0, DXGKDDI_WDDMv3_0, "WDDM 3.0" },
#endif
#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM2_9)
            { 0x2900u, DXGKDDI_INTERFACE_VERSION_WDDM2_9, DXGKDDI_WDDMv2_9, "WDDM 2.9" },
#endif
#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM2_7)
            { 0x2700u, DXGKDDI_INTERFACE_VERSION_WDDM2_7, DXGKDDI_WDDMv2_7, "WDDM 2.7" },
#endif
#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM2_6)
            { 0x2600u, DXGKDDI_INTERFACE_VERSION_WDDM2_6, DXGKDDI_WDDMv2_6, "WDDM 2.6" },
#endif
            { 0x2200u, DXGKDDI_INTERFACE_VERSION_WDDM2_2, DXGKDDI_WDDMv2_2, "WDDM 2.2" },
            { 0x2100u, DXGKDDI_INTERFACE_VERSION_WDDM2_1, DXGKDDI_WDDMv2_1, "WDDM 2.1" },
        };
        const ULONG capVer = g_SunxiWddmTargetVersion ? g_SunxiWddmTargetVersion : 0x3200u;
        for (ULONG idx = 0u; idx < ARRAYSIZE(kLadder); ++idx) {
            if (kLadder[idx].targetKey > capVer && idx + 1u < ARRAYSIZE(kLadder)) continue;
            populateInit(&init, kLadder[idx].ddiVer, kLadder[idx].wddmVer);
            s = DxgkInitialize(driverObject, registryPath, &init);
            if (NT_SUCCESS(s)) {
                SunxiGpuLog("SUNXI_KMD: %s (DDI 0x%lx, WDDM 0x%04lx) initialized cleanly\n",
                            kLadder[idx].name, init.Version, static_cast<ULONG>(g_ActiveWddmVersion));
                break;
            }
            SunxiGpuLog("SUNXI_KMD: %s DxgkInitialize failed 0x%08lx; falling back\n",
                        kLadder[idx].name, static_cast<ULONG>(s));
        }
    } else if (g_SunxiWddmGpuMmu >= 2u) {
        populateInit(&init, DXGKDDI_INTERFACE_VERSION_WDDM2_1, DXGKDDI_WDDMv2_1);
        s = DxgkInitialize(driverObject, registryPath, &init);
    } else {
        populateInit(&init, DXGKDDI_INTERFACE_VERSION_WDDM2_0, DXGKDDI_WDDMv2);
        s = DxgkInitialize(driverObject, registryPath, &init);
    }
    TraceLoggingWrite(SunxiTrace, "WddmRender",
        TraceLoggingString("DxgkInitialize", "Step"),
        TraceLoggingHexUInt32(init.Version, "DdiVersion"),
        TraceLoggingHexUInt32(static_cast<ULONG>(g_ActiveWddmVersion), "WddmVersion"),
        TraceLoggingNTStatus(s, "Status"));
    SunxiGpuLog(
        "SUNXI_KMD: render driver DDI 0x%lx WDDM 0x%04lx DxgkInitialize 0x%08lx\n",
        static_cast<ULONG>(init.Version),
        static_cast<ULONG>(g_ActiveWddmVersion),
        static_cast<ULONG>(s));
    return s;
}
